/*
 * Unixlib for winecoreaudio driver.
 *
 * Copyright 2011 Andrew Eikum for CodeWeavers
 * Copyright 2021 Huw Davies
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */
#if 0
#pragma makedep unix
#endif

#include "config.h"

#define LoadResource __carbon_LoadResource
#define CompareString __carbon_CompareString
#define GetCurrentThread __carbon_GetCurrentThread
#define GetCurrentProcess __carbon_GetCurrentProcess

#include <stdarg.h>

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <fenv.h>
#include <unistd.h>

#include <CoreAudio/CoreAudio.h>
#include <AudioToolbox/AudioFormat.h>
#include <AudioToolbox/AudioConverter.h>
#include <AudioUnit/AudioUnit.h>
#include <vecLib/vDSP.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/semaphore.h>
#include <mach/thread_policy.h>
#include <os/lock.h>
#include <os/workgroup.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdckdint.h>

#undef LoadResource
#undef CompareString
#undef GetCurrentThread
#undef GetCurrentProcess
#undef _CDECL

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winnls.h"
#include "winreg.h"
#include "winternl.h"
#include "mmdeviceapi.h"
#include "initguid.h"
#include "audioclient.h"
#include "wine/debug.h"
#include "wine/unixlib.h"

#include "unixlib.h"
#include "volume_scale.h"

#if !defined(MAC_OS_VERSION_12_0) || MAC_OS_X_VERSION_MAX_ALLOWED < MAC_OS_VERSION_12_0
#define kAudioObjectPropertyElementMain kAudioObjectPropertyElementMaster
#endif

WINE_DEFAULT_DEBUG_CHANNEL(coreaudio);

struct coreaudio_stream
{
    os_unfair_lock lock;
    pthread_mutex_t unit_lock; /* serializes AudioUnit start/stop/reconfig; never taken in RT callbacks */
    AudioComponentInstance unit;
    AudioConverterRef converter;
    AudioStreamBasicDescription dev_desc; /* audio unit format, not necessarily the same as fmt */
    AudioDeviceID dev_id;

    EDataFlow flow;
    DWORD flags;
    AUDCLNT_SHAREMODE share;
    _Atomic HANDLE event;

    _Atomic BOOL playing, unit_started;
    _Atomic BOOL please_quit;
    BOOL follow_default, alive_listener_added;
    _Atomic BOOL invalidated;
    struct coreaudio_stream *alive_next;
    semaphore_t cb_sem;
    BOOL cb_sem_valid;
    _Atomic BOOL cb_pending;
    _Atomic UINT32 cb_frames_accum;
    enum ca_sample_format sample_fmt;
    _Atomic float *channel_volumes;
    _Atomic bool volume_unity, volume_muted;
    _Atomic BOOL hw_volume_active;
    BOOL underrun_fade_in;
    REFERENCE_TIME period;
    UINT32 period_frames;
    UINT32 bufsize_frames, resamp_bufsize_frames;
    UINT32 lcl_offs_frames, held_frames, wri_offs_frames, tmp_buffer_frames;
    _Atomic UINT64 render_read_frames, render_write_frames;
    UINT32 cap_bufsize_frames, cap_offs_frames, cap_held_frames;
    UINT32 wrap_bufsize_frames;
    UINT64 written_frames;
    INT32 getbuf_last;
    WAVEFORMATEX *fmt;
    BYTE *local_buffer, *cap_buffer, *wrap_buffer, *resamp_buffer, *tmp_buffer;
};

static constexpr REFERENCE_TIME def_period = 100'000;
static constexpr REFERENCE_TIME min_period =  50'000;
static constexpr UINT32 ca_declick_ramp_frames = 16u;
static constexpr AudioObjectPropertyAddress ca_device_alive_addr = {
    kAudioDevicePropertyDeviceIsAlive,
    kAudioObjectPropertyScopeGlobal,
    kAudioObjectPropertyElementMain,
};

static ULONG_PTR zero_bits = 0;

static NTSTATUS unix_not_implemented(void *args)
{
    return STATUS_SUCCESS;
}

static HRESULT osstatus_to_hresult(OSStatus sc)
{
    switch(sc){
    case kAudioFormatUnsupportedDataFormatError:
    case kAudioFormatUnknownFormatError:
    case kAudioDeviceUnsupportedFormatError:
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    case kAudioHardwareBadDeviceError:
        return AUDCLNT_E_DEVICE_INVALIDATED;
    }
    return E_FAIL;
}

static struct coreaudio_stream *handle_get_stream(stream_handle h)
{
    return (struct coreaudio_stream *)(UINT_PTR)h;
}

/* copied from kernelbase */
static int muldiv( int a, int b, int c )
{
    LONGLONG ret;

    if (!c) return -1;

    /* We want to deal with a positive divisor to simplify the logic. */
    if (c < 0)
    {
        a = -a;
        c = -c;
    }

    /* If the result is positive, we "add" to round. else, we subtract to round. */
    if ((a < 0 && b < 0) || (a >= 0 && b >= 0))
        ret = (((LONGLONG)a * b) + (c / 2)) / c;
    else
        ret = (((LONGLONG)a * b) - (c / 2)) / c;

    if (ret > 2147483647 || ret < -2147483647) return -1;
    return ret;
}

static AudioObjectPropertyScope get_scope(EDataFlow flow)
{
    return (flow == eRender) ? kAudioDevicePropertyScopeOutput : kAudioDevicePropertyScopeInput;
}

static BOOL device_has_channels(AudioDeviceID device, EDataFlow flow)
{
    AudioObjectPropertyAddress addr;
    AudioBufferList *buffers;
    BOOL ret = FALSE;
    OSStatus sc;
    UInt32 size;
    int i;

    addr.mSelector = kAudioDevicePropertyStreamConfiguration;
    addr.mScope = get_scope(flow);
    addr.mElement = 0;

    sc = AudioObjectGetPropertyDataSize(device, &addr, 0, NULL, &size);
    if(sc != noErr){
        WARN("Unable to get _StreamConfiguration property size for device %u: %x\n",
             (unsigned int)device, (int)sc);
        return FALSE;
    }

    buffers = malloc(size);
    if(!buffers) return FALSE;

    sc = AudioObjectGetPropertyData(device, &addr, 0, NULL, &size, buffers);
    if(sc != noErr){
        WARN("Unable to get _StreamConfiguration property for device %u: %x\n",
             (unsigned int)device, (int)sc);
        free(buffers);
        return FALSE;
    }

    for(i = 0; i < buffers->mNumberBuffers; i++){
        if(buffers->mBuffers[i].mNumberChannels > 0){
            ret = TRUE;
            break;
        }
    }
    free(buffers);
    return ret;
}

static NTSTATUS unix_process_attach(void *args)
{
#ifdef _WIN64
    if (NtCurrentTeb()->WowTebOffset)
    {
        SYSTEM_BASIC_INFORMATION info;

        NtQuerySystemInformation(SystemEmulationBasicInformation, &info, sizeof(info), NULL);
        zero_bits = (ULONG_PTR)info.HighestUserAddress | 0x7fffffff;
    }
#endif
    return STATUS_SUCCESS;
}

static NTSTATUS unix_main_loop(void *args)
{
    struct main_loop_params *params = args;
    NtSetEvent(params->event, NULL);
    return STATUS_SUCCESS;
}

/* Hide virtual audio devices (Steam Streaming, Teams, loopback, ...) from apps.
 * Some games hang forever enumerating them; physical (built-in/USB/Bluetooth)
 * and aggregate devices are left untouched. */
static BOOL device_is_hidden_virtual(AudioDeviceID device)
{
    AudioObjectPropertyAddress addr;
    UInt32 transport, size;
    OSStatus sc;

    addr.mSelector = kAudioDevicePropertyTransportType;
    addr.mScope = kAudioObjectPropertyScopeGlobal;
    addr.mElement = kAudioObjectPropertyElementMain;
    size = sizeof(transport);
    sc = AudioObjectGetPropertyData(device, &addr, 0, NULL, &size, &transport);
    if(sc != noErr) return FALSE;
    return transport == kAudioDeviceTransportTypeVirtual;
}

static NTSTATUS unix_get_endpoint_ids(void *args)
{
    struct get_endpoint_ids_params *params = args;
    unsigned int num_devices, i, needed, offset;
    AudioDeviceID *devices, default_id;
    AudioObjectPropertyAddress addr;
    struct endpoint *endpoint;
    UInt32 devsize, size;
    struct endpoint_info
    {
        CFStringRef name;
        CFStringRef uid;
        AudioDeviceID id;
    } *info;
    OSStatus sc;
    UniChar *ptr;

    params->num = 0;
    params->default_idx = 0;

    addr.mScope = kAudioObjectPropertyScopeGlobal;
    addr.mElement = kAudioObjectPropertyElementMain;
    if(params->flow == eRender) addr.mSelector = kAudioHardwarePropertyDefaultOutputDevice;
    else if(params->flow == eCapture) addr.mSelector = kAudioHardwarePropertyDefaultInputDevice;
    else{
        params->result = E_INVALIDARG;
        return STATUS_SUCCESS;
    }

    size = sizeof(default_id);
    sc = AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &size, &default_id);
    if(sc != noErr){
        WARN("Getting _DefaultInputDevice property failed: %x\n", (int)sc);
        default_id = -1;
    }

    addr.mSelector = kAudioHardwarePropertyDevices;
    sc = AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, NULL, &devsize);
    if(sc != noErr){
        WARN("Getting _Devices property size failed: %x\n", (int)sc);
        params->result = osstatus_to_hresult(sc);
        return STATUS_SUCCESS;
    }

    num_devices = devsize / sizeof(AudioDeviceID);
    devices = malloc(devsize);
    info = malloc(num_devices * sizeof(*info));
    if(!devices || !info){
        free(info);
        free(devices);
        params->result = E_OUTOFMEMORY;
        return STATUS_SUCCESS;
    }

    sc = AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &devsize, devices);
    if(sc != noErr){
        WARN("Getting _Devices property failed: %x\n", (int)sc);
        free(info);
        free(devices);
        params->result = osstatus_to_hresult(sc);
        return STATUS_SUCCESS;
    }

    addr.mScope = get_scope(params->flow);
    addr.mElement = 0;

    for(i = 0; i < num_devices; i++){
        if(!device_has_channels(devices[i], params->flow)) continue;
        if(device_is_hidden_virtual(devices[i])) continue;

        addr.mSelector = kAudioObjectPropertyName;
        size = sizeof(CFStringRef);
        sc = AudioObjectGetPropertyData(devices[i], &addr, 0, NULL, &size, &info[params->num].name);
        if(sc != noErr){
            WARN("Unable to get _Name property for device %u: %x\n",
                 (unsigned int)devices[i], (int)sc);
            continue;
        }

        addr.mSelector = kAudioDevicePropertyDeviceUID;
        size = sizeof(CFStringRef);
        sc = AudioObjectGetPropertyData(devices[i], &addr, 0, NULL, &size, &info[params->num].uid);
        if(sc != noErr){
            WARN("Unable to get UID property for device %u: %x\n",
                 (unsigned int)devices[i], (int)sc);
            continue;
        }

        info[params->num++].id = devices[i];
    }
    free(devices);

    offset = needed = sizeof(*endpoint) * params->num;
    endpoint = params->endpoints;

    for(i = 0; i < params->num; i++){
        const SIZE_T name_len = CFStringGetLength(info[i].name) + 1;
        CFIndex device_len;

        CFStringGetBytes(info[i].uid, CFRangeMake(0, CFStringGetLength(info[i].uid)), kCFStringEncodingUTF8,
                         0, false, NULL, 0, &device_len);
        device_len++;   /* for null terminator */

        needed += name_len * sizeof(WCHAR) + ((device_len + 1) & ~1);

        if(needed <= params->size){
            endpoint->name = offset;
            ptr = (UniChar *)((char *)params->endpoints + offset);
            CFStringGetCharacters(info[i].name, CFRangeMake(0, name_len - 1), ptr);
            ptr[name_len - 1] = 0;
            offset += name_len * sizeof(WCHAR);

            endpoint->device = offset;
            CFStringGetBytes(info[i].uid, CFRangeMake(0, CFStringGetLength(info[i].uid)), kCFStringEncodingUTF8,
                             0, false, (UInt8 *)params->endpoints + offset, params->size - offset, NULL);
            ((char *)params->endpoints)[offset + device_len - 1] = '\0';
            offset += (device_len + 1) & ~1;

            endpoint++;
        }
        CFRelease(info[i].name);
        CFRelease(info[i].uid);
        if(info[i].id == default_id) params->default_idx = i;
    }
    free(info);

    if(needed > params->size){
        params->size = needed;
        params->result = HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }
    else params->result = S_OK;

    return STATUS_SUCCESS;
}

static WAVEFORMATEX *clone_format(const WAVEFORMATEX *fmt)
{
    WAVEFORMATEX *ret;
    size_t size;

    if(fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE)
        size = sizeof(WAVEFORMATEXTENSIBLE);
    else
        size = sizeof(WAVEFORMATEX);

    ret = malloc(size);
    if(!ret)
        return NULL;

    memcpy(ret, fmt, size);

    ret->cbSize = size - sizeof(WAVEFORMATEX);

    return ret;
}

static void silence_buffer(struct coreaudio_stream *stream, BYTE *buffer, UINT32 frames)
{
    WAVEFORMATEXTENSIBLE *fmtex = (WAVEFORMATEXTENSIBLE*)stream->fmt;
    if((stream->fmt->wFormatTag == WAVE_FORMAT_PCM ||
        (stream->fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
         IsEqualGUID(&fmtex->SubFormat, &KSDATAFORMAT_SUBTYPE_PCM))) &&
       stream->fmt->wBitsPerSample == 8)
        memset(buffer, 128, frames * stream->fmt->nBlockAlign);
    else
        memset(buffer, 0, frames * stream->fmt->nBlockAlign);
}

[[nodiscard]] static enum ca_sample_format ca_sample_format_from_wave(const WAVEFORMATEX *fmt)
{
    auto fmtex = (const WAVEFORMATEXTENSIBLE *)fmt;
    bool is_float = (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) ||
        (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
         IsEqualGUID(&fmtex->SubFormat, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT));
    bool is_pcm = (fmt->wFormatTag == WAVE_FORMAT_PCM) ||
        (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
         IsEqualGUID(&fmtex->SubFormat, &KSDATAFORMAT_SUBTYPE_PCM));

    if (is_float && fmt->wBitsPerSample == 32) return CA_FMT_FLOAT32;
    if (is_pcm)
    {
        switch (fmt->wBitsPerSample)
        {
        case 8:  return CA_FMT_PCM8;
        case 16: return CA_FMT_PCM16;
        case 24: return CA_FMT_PCM24;
        case 32: return CA_FMT_PCM32;
        }
    }
    return CA_FMT_OTHER;
}

static AudioDeviceID get_default_device(EDataFlow flow)
{
    AudioDeviceID dev_id = kAudioObjectUnknown;
    UInt32 size = sizeof(dev_id);
    AudioObjectPropertyAddress addr = {
        flow == eCapture ? kAudioHardwarePropertyDefaultInputDevice
                         : kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
    };

    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &size, &dev_id) != noErr)
        return kAudioObjectUnknown;
    return dev_id;
}

static AudioDeviceID ca_stream_live_device(struct coreaudio_stream *stream)
{
    AudioDeviceID dev_id = stream->dev_id;

    if (stream->follow_default)
    {
        AudioDeviceID live = get_default_device(stream->flow);
        if (live != kAudioObjectUnknown)
            dev_id = live;
    }
    return dev_id;
}

/* Query CoreAudio HAL real-time AudioWorkgroup for a stream so Wine's WASAPI
 * timer and render producer threads schedule in the same deadline workgroup as
 * CoreAudio's RT I/O thread on Apple Silicon. Caller owns returned reference
 * via os_release(). */
[[nodiscard]] static os_workgroup_t ca_copy_audio_workgroup(struct coreaudio_stream *stream)
{
    os_workgroup_t wg = NULL;
    UInt32 size = sizeof(wg);
    AudioDeviceID dev_id;
    AudioObjectPropertyAddress addr;

    pthread_mutex_lock(&stream->unit_lock);
    if (stream->unit)
    {
        if (AudioUnitGetProperty(stream->unit, kAudioOutputUnitProperty_OSWorkgroup,
                kAudioUnitScope_Global, 0, &wg, &size) != noErr)
            wg = NULL;
    }
    pthread_mutex_unlock(&stream->unit_lock);

    if (wg)
        return wg;

    dev_id = ca_stream_live_device(stream);
    if (dev_id == kAudioObjectUnknown)
        return NULL;

    addr.mSelector = kAudioDevicePropertyIOThreadOSWorkgroup;
    addr.mScope = kAudioObjectPropertyScopeGlobal;
    addr.mElement = kAudioObjectPropertyElementMain;
    size = sizeof(wg);
    if (AudioObjectGetPropertyData(dev_id, &addr, 0, NULL, &size, &wg) != noErr)
        return NULL;
    return wg;
}

struct ca_thread_wg_tls
{
    os_workgroup_t wg;
    os_workgroup_join_token_s token;
    AudioDeviceID dev_id;
    uint8_t attempts;
    bool joined;
    bool attempted;
    bool rt_promoted;
};

static constexpr uint8_t CA_WG_MAX_ATTEMPTS = 4;

static mach_timebase_info_data_t ca_timebase;

/* Promote a dedicated audio thread into XNU's real-time deadline band (PRI 97R)
 * so os_workgroup_join() places it inside CoreAudio HAL's RT AudioWorkgroup
 * instead of competing with game/compiler threads in timeshare QoS. */
static void ca_promote_thread_realtime(REFERENCE_TIME period_100ns)
{
    thread_time_constraint_policy_data_t pol = {};
    uint64_t period_ns = period_100ns > 0 ? (uint64_t)period_100ns * 100ULL : 10'000'000ULL;

    if (period_ns <  2'000'000ULL) period_ns =  2'000'000ULL;
    if (period_ns > 25'000'000ULL) period_ns = 25'000'000ULL;

    if (!ca_timebase.denom || !ca_timebase.numer)
        return;

    uint64_t comp_ns  = (period_ns * 3) / 5;    /* 6.0 ms @ 10 ms period (Rosetta 2 headroom) */
    uint64_t const_ns = (period_ns * 4) / 5;    /* 8.0 ms @ 10 ms period */
    if (comp_ns < 1'000'000ULL) comp_ns = 1'000'000ULL;
    if (const_ns <= comp_ns)    const_ns = comp_ns + 1'000'000ULL;

    pol.period      = (uint32_t)(((__uint128_t)period_ns * ca_timebase.denom) / ca_timebase.numer);
    pol.computation = (uint32_t)(((__uint128_t)comp_ns   * ca_timebase.denom) / ca_timebase.numer);
    pol.constraint  = (uint32_t)(((__uint128_t)const_ns  * ca_timebase.denom) / ca_timebase.numer);
    pol.preemptible = 1;

    thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
                      (thread_policy_t)&pol, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}

static pthread_once_t ca_thread_wg_once = PTHREAD_ONCE_INIT;
static pthread_key_t ca_thread_wg_key;

static void ca_thread_wg_destructor(void *ptr)
{
    struct ca_thread_wg_tls *tls = ptr;

    if (!tls) return;
    if (tls->joined && tls->wg)
        os_workgroup_leave(tls->wg, &tls->token);
    if (tls->wg)
        os_release(tls->wg);
    free(tls);
}

static void ca_thread_wg_init_key(void)
{
    mach_timebase_info(&ca_timebase);
    pthread_key_create(&ca_thread_wg_key, ca_thread_wg_destructor);
}

/* Both the timer and render producer own their membership through pthread TLS.
 * Wine can terminate either thread without returning from its audio loop. The
 * TLS destructor must leave the workgroup before libdispatch checks it at exit.
 * Steady-state cost after first join is a TLS read and integer comparison. */
static void ca_thread_join_workgroup(struct coreaudio_stream *stream, bool realtime)
{
    struct ca_thread_wg_tls *tls;
    AudioDeviceID target_dev;
    os_workgroup_t wg;
    bool unit_started;
    sigset_t quit_mask, previous_mask;

    pthread_once(&ca_thread_wg_once, ca_thread_wg_init_key);
    tls = pthread_getspecific(ca_thread_wg_key);
    target_dev = stream->dev_id;

    if (tls && tls->attempted && tls->dev_id == target_dev)
        return;

    /* Wait until AudioOutputUnitStart() has succeeded before trying to join
     * or latching TLS state: WASAPI clients like FAudio pre-fill via
     * GetBuffer() before IAudioClient::Start(), when the AudioUnit's HAL
     * workgroup is not running yet. */
    os_unfair_lock_lock(&stream->lock);
    unit_started = stream->unit_started;
    os_unfair_lock_unlock(&stream->lock);
    if (!unit_started)
        return;

    sigemptyset(&quit_mask);
    sigaddset(&quit_mask, SIGQUIT);

    if (!tls)
    {
        if (!(tls = calloc(1, sizeof(*tls))))
            return;
        if (pthread_setspecific(ca_thread_wg_key, tls) != 0)
        {
            free(tls);
            return;
        }
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    }
    else if (tls->dev_id != target_dev)
    {
        pthread_sigmask(SIG_BLOCK, &quit_mask, &previous_mask);
        if (tls->joined && tls->wg)
        {
            os_workgroup_leave(tls->wg, &tls->token);
            os_release(tls->wg);
            tls->wg = nullptr;
            tls->joined = false;
        }
        tls->attempts = 0;
        tls->attempted = false;
        pthread_sigmask(SIG_SETMASK, &previous_mask, NULL);
    }

    tls->dev_id = target_dev;
    if (!tls->rt_promoted && realtime && !pthread_main_np())
    {
        ca_promote_thread_realtime(stream->period);
        tls->rt_promoted = true;
    }
    wg = ca_copy_audio_workgroup(stream);
    if (wg)
    {
        /* SIGQUIT invokes pthread_exit in Wine. Publish membership atomically
         * with respect to that signal so the destructor always has its token. */
        pthread_sigmask(SIG_BLOCK, &quit_mask, &previous_mask);
        tls->token = (os_workgroup_join_token_s){};
        if (os_workgroup_join(wg, &tls->token) == 0)
        {
            tls->wg = wg;
            tls->joined = true;
            tls->attempted = true;
            pthread_sigmask(SIG_SETMASK, &previous_mask, NULL);
            return;
        }
        os_release(wg);
        pthread_sigmask(SIG_SETMASK, &previous_mask, NULL);
    }
    if (++tls->attempts >= CA_WG_MAX_ATTEMPTS)
        tls->attempted = true;
}

static void ca_thread_leave_workgroup(void)
{
    sigset_t quit_mask, previous_mask;
    struct ca_thread_wg_tls *tls;

    sigemptyset(&quit_mask);
    sigaddset(&quit_mask, SIGQUIT);
    pthread_sigmask(SIG_BLOCK, &quit_mask, &previous_mask);
    tls = pthread_getspecific(ca_thread_wg_key);
    pthread_setspecific(ca_thread_wg_key, NULL);
    ca_thread_wg_destructor(tls);
    pthread_sigmask(SIG_SETMASK, &previous_mask, NULL);
}

static UINT32 ca_query_hal_buffer_frames(AudioDeviceID dev_id, EDataFlow flow, DWORD stream_rate)
{
    AudioObjectPropertyAddress addr;
    UInt32 hal_frames = 0, size;
    Float64 dev_rate = 0.0;

    if (dev_id == kAudioObjectUnknown || !stream_rate)
        return 0;

    addr.mSelector = kAudioDevicePropertyBufferFrameSize;
    addr.mScope = get_scope(flow);
    addr.mElement = kAudioObjectPropertyElementMain;
    size = sizeof(hal_frames);
    if (AudioObjectGetPropertyData(dev_id, &addr, 0, NULL, &size, &hal_frames) != noErr || !hal_frames)
        return 0;

    addr.mSelector = kAudioDevicePropertyNominalSampleRate;
    size = sizeof(dev_rate);
    if (AudioObjectGetPropertyData(dev_id, &addr, 0, NULL, &size, &dev_rate) != noErr || dev_rate <= 0.0)
        return hal_frames;

    return (UINT32)muldiv((int)hal_frames, (int)stream_rate, (int)(dev_rate + 0.5));
}

/* Registry of streams with an active ca_device_alive_cb listener.
 * AudioObjectRemovePropertyListener() does not wait for already-queued HAL
 * callbacks, so ca_alive_list_lock serializes callback dereference +
 * semaphore_signal against unix_release_stream's semaphore_destroy + free.
 * Lock order: ca_alive_list_lock -> stream->lock (never reversed). */
static os_unfair_lock ca_alive_list_lock = OS_UNFAIR_LOCK_INIT;
static struct coreaudio_stream *ca_alive_list;

static void ca_alive_list_add(struct coreaudio_stream *stream)
{
    os_unfair_lock_lock(&ca_alive_list_lock);
    stream->alive_next = ca_alive_list;
    ca_alive_list = stream;
    os_unfair_lock_unlock(&ca_alive_list_lock);
}

static void ca_alive_list_remove(struct coreaudio_stream *stream)
{
    os_unfair_lock_lock(&ca_alive_list_lock);
    for (struct coreaudio_stream **pp = &ca_alive_list; *pp; pp = &(*pp)->alive_next)
    {
        if (*pp == stream)
        {
            *pp = stream->alive_next;
            stream->alive_next = nullptr;
            break;
        }
    }
    os_unfair_lock_unlock(&ca_alive_list_lock);
}

/* Native CoreAudio dispatch callback: MUST NOT call Wine Nt* syscalls. */
static OSStatus ca_device_alive_cb(AudioObjectID obj, UInt32,
        const AudioObjectPropertyAddress *, void *user)
{
    UInt32 alive = 1, size = sizeof(alive);
    auto sc = AudioObjectGetPropertyData(obj, &ca_device_alive_addr, 0, nullptr, &size, &alive);

    if (sc != noErr || !alive)
    {
        os_unfair_lock_lock(&ca_alive_list_lock);
        struct coreaudio_stream *found = nullptr;
        for (struct coreaudio_stream *it = ca_alive_list; it; it = it->alive_next)
        {
            if (it == user)
            {
                found = it;
                break;
            }
        }
        if (found)
        {
            bool wake = false;
            semaphore_t cb_sem = MACH_PORT_NULL;
            os_unfair_lock_lock(&found->lock);
            atomic_store_explicit(&found->invalidated, TRUE, memory_order_release);
            atomic_store_explicit(&found->playing, FALSE, memory_order_release);
            if (found->cb_sem_valid && !atomic_exchange_explicit(&found->cb_pending, TRUE, memory_order_acq_rel))
            {
                cb_sem = found->cb_sem;
                wake = true;
            }
            os_unfair_lock_unlock(&found->lock);
            if (wake)
                semaphore_signal(cb_sem);
        }
        os_unfair_lock_unlock(&ca_alive_list_lock);
    }
    return noErr;
}

/* CA is pulling data from us */
static OSStatus ca_render_cb(void *user, AudioUnitRenderActionFlags *flags,
        const AudioTimeStamp *ts, UInt32 bus, UInt32 nframes,
        AudioBufferList *data)
{
    struct coreaudio_stream *stream = user;
    UINT32 to_copy_bytes = 0, to_copy_frames = 0;
    BOOL wake_event = FALSE;

    /* Lock-free SPSC consumer on CoreAudio's RT IOProc thread (PRI 97R):
     * never takes os_unfair_lock or any blocking primitive. */
    if(atomic_load_explicit(&stream->playing, memory_order_acquire) &&
       !atomic_load_explicit(&stream->invalidated, memory_order_acquire)){
        UINT64 r = atomic_load_explicit(&stream->render_read_frames, memory_order_relaxed);
        UINT64 w = atomic_load_explicit(&stream->render_write_frames, memory_order_acquire);
        UINT32 held = (w >= r) ? (UINT32)(w - r) : 0;
        UINT32 lcl_offs = (UINT32)(r % stream->bufsize_frames);
        UINT32 lcl_offs_bytes = lcl_offs * stream->fmt->nBlockAlign;
        UINT32 chunk_bytes = (stream->bufsize_frames - lcl_offs) * stream->fmt->nBlockAlign;

        to_copy_frames = min(nframes, held);
        to_copy_bytes = to_copy_frames * stream->fmt->nBlockAlign;

        if(to_copy_bytes > chunk_bytes){
            memcpy(data->mBuffers[0].mData, stream->local_buffer + lcl_offs_bytes, chunk_bytes);
            memcpy(((BYTE *)data->mBuffers[0].mData) + chunk_bytes, stream->local_buffer, to_copy_bytes - chunk_bytes);
        }else if(to_copy_bytes){
            memcpy(data->mBuffers[0].mData, stream->local_buffer + lcl_offs_bytes, to_copy_bytes);
        }

        /* Publish consumed frames immediately so the producer can reclaim ring space. */
        if(to_copy_frames)
            atomic_store_explicit(&stream->render_read_frames, r + to_copy_frames, memory_order_release);

        if(to_copy_frames){
            bool muted = atomic_load_explicit(&stream->volume_muted, memory_order_acquire);
            bool unity = atomic_load_explicit(&stream->volume_unity, memory_order_acquire);
            BOOL hw_vol = atomic_load_explicit(&stream->hw_volume_active, memory_order_acquire);
            if(muted){
                silence_buffer(stream, data->mBuffers[0].mData, to_copy_frames);
            }else if(!unity && !hw_vol){
                UINT32 nch = stream->fmt->nChannels, ch;
                float stack_gains[32];
                if(nch <= ARRAY_SIZE(stack_gains)){
                    for(ch = 0; ch < nch; ++ch)
                        stack_gains[ch] = atomic_load_explicit(&stream->channel_volumes[ch], memory_order_relaxed);
                    if(stream->sample_fmt == CA_FMT_FLOAT32){
                        float *buf = (float *)data->mBuffers[0].mData;
                        for(ch = 0; ch < nch; ++ch)
                            vDSP_vsmul(buf + ch, (vDSP_Stride)nch, &stack_gains[ch],
                                       buf + ch, (vDSP_Stride)nch, (vDSP_Length)to_copy_frames);
                    }else{
                        ca_scale_pcm_frames(data->mBuffers[0].mData, to_copy_frames,
                                nch, stream->sample_fmt, stack_gains);
                    }
                }
            }

            if(stream->underrun_fade_in){
                auto ramp = min(to_copy_frames, ca_declick_ramp_frames);
                ca_fade_pcm_frames(data->mBuffers[0].mData, ramp,
                        stream->fmt->nChannels, stream->sample_fmt, true);
                stream->underrun_fade_in = FALSE;
            }
            if(nframes > to_copy_frames){
                /* De-click partial underrun tail instead of a hard step to 0. */
                auto ramp = min(to_copy_frames, ca_declick_ramp_frames);
                auto tail = ((BYTE *)data->mBuffers[0].mData) +
                        (to_copy_frames - ramp) * stream->fmt->nBlockAlign;
                ca_fade_pcm_frames(tail, ramp, stream->fmt->nChannels, stream->sample_fmt, false);
                stream->underrun_fade_in = TRUE;
            }
        }else if(nframes > 0){
            stream->underrun_fade_in = TRUE;
        }

        if(stream->cb_sem_valid && atomic_load_explicit(&stream->event, memory_order_acquire) && stream->period_frames){
            UINT32 cur = atomic_fetch_add_explicit(&stream->cb_frames_accum, nframes, memory_order_acq_rel) + nframes;
            if(cur > stream->bufsize_frames){
                UINT32 expected = cur;
                while(expected > stream->bufsize_frames &&
                      !atomic_compare_exchange_weak_explicit(&stream->cb_frames_accum, &expected,
                                                             stream->bufsize_frames,
                                                             memory_order_acq_rel, memory_order_relaxed))
                    ;
                cur = stream->bufsize_frames;
            }
            if(cur >= stream->period_frames &&
               !atomic_exchange_explicit(&stream->cb_pending, TRUE, memory_order_acq_rel))
                wake_event = TRUE;
        }
    }

    if(nframes > to_copy_frames)
        silence_buffer(stream, ((BYTE *)data->mBuffers[0].mData) + to_copy_bytes, nframes - to_copy_frames);

    /* Non-blocking RT-safe Mach signal to unix_timer_loop (Wine thread). */
    if(wake_event)
        semaphore_signal(stream->cb_sem);

    return noErr;
}

static void ca_wrap_buffer(BYTE *dst, UINT32 dst_offs, UINT32 dst_bytes,
                           BYTE *src, UINT32 src_bytes)
{
    UINT32 chunk_bytes = dst_bytes - dst_offs;

    if(chunk_bytes < src_bytes){
        memcpy(dst + dst_offs, src, chunk_bytes);
        memcpy(dst, src + chunk_bytes, src_bytes - chunk_bytes);
    }else
        memcpy(dst + dst_offs, src, src_bytes);
}

/* we need to trigger CA to pull data from the device and give it to us
 *
 * raw data from CA is stored in cap_buffer, possibly via wrap_buffer
 *
 * raw data is resampled from cap_buffer into resamp_buffer in period-size
 * chunks and copied to local_buffer
 */
static OSStatus ca_capture_cb(void *user, AudioUnitRenderActionFlags *flags,
                              const AudioTimeStamp *ts, UInt32 bus, UInt32 nframes,
                              AudioBufferList *data)
{
    struct coreaudio_stream *stream = user;
    AudioBufferList list;
    OSStatus sc;
    UINT32 cap_wri_offs_frames;

    os_unfair_lock_lock(&stream->lock);

    cap_wri_offs_frames = (stream->cap_offs_frames + stream->cap_held_frames) % stream->cap_bufsize_frames;

    list.mNumberBuffers = 1;
    list.mBuffers[0].mNumberChannels = stream->fmt->nChannels;
    list.mBuffers[0].mDataByteSize = nframes * stream->fmt->nBlockAlign;

    if(!stream->playing || cap_wri_offs_frames + nframes > stream->cap_bufsize_frames){
        if(stream->wrap_bufsize_frames < nframes){
            free(stream->wrap_buffer);
            stream->wrap_buffer = malloc(list.mBuffers[0].mDataByteSize);
            stream->wrap_bufsize_frames = nframes;
        }

        list.mBuffers[0].mData = stream->wrap_buffer;
    }else
        list.mBuffers[0].mData = stream->cap_buffer + cap_wri_offs_frames * stream->fmt->nBlockAlign;

    sc = AudioUnitRender(stream->unit, flags, ts, bus, nframes, &list);
    if(sc != noErr){
        os_unfair_lock_unlock(&stream->lock);
        return sc;
    }

    if(stream->playing && !stream->invalidated){
        UINT32 added_frames = list.mBuffers[0].mDataByteSize / stream->fmt->nBlockAlign;

        if(list.mBuffers[0].mData == stream->wrap_buffer){
            ca_wrap_buffer(stream->cap_buffer,
                    cap_wri_offs_frames * stream->fmt->nBlockAlign,
                    stream->cap_bufsize_frames * stream->fmt->nBlockAlign,
                    stream->wrap_buffer, list.mBuffers[0].mDataByteSize);
        }

        stream->cap_held_frames += added_frames;
        if(stream->cap_held_frames > stream->cap_bufsize_frames){
            stream->cap_offs_frames += stream->cap_held_frames % stream->cap_bufsize_frames;
            stream->cap_offs_frames %= stream->cap_bufsize_frames;
            stream->cap_held_frames = stream->cap_bufsize_frames;
        }

        if(stream->cb_sem_valid && stream->event && stream->period_frames){
            stream->cb_frames_accum += added_frames;
            if(stream->cb_frames_accum >= stream->period_frames){
                BOOL wake = FALSE;
                stream->cb_frames_accum %= stream->period_frames;
                if(!stream->cb_pending){
                    stream->cb_pending = TRUE;
                    wake = TRUE;
                }
                os_unfair_lock_unlock(&stream->lock);
                if(wake)
                    semaphore_signal(stream->cb_sem);
                return noErr;
            }
        }
    }

    os_unfair_lock_unlock(&stream->lock);
    return noErr;
}

[[nodiscard]] static AudioComponentInstance get_audiounit(EDataFlow dataflow, AudioDeviceID adevid, BOOL follow_default)
{
    AudioComponentInstance unit;
    AudioComponent comp;
    AudioComponentDescription desc = {};
    OSStatus sc;

    desc.componentType = kAudioUnitType_Output;
    desc.componentSubType = (dataflow == eRender && follow_default)
        ? kAudioUnitSubType_DefaultOutput
        : kAudioUnitSubType_HALOutput;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;

    if(!(comp = AudioComponentFindNext(NULL, &desc))){
        WARN("AudioComponentFindNext failed\n");
        return NULL;
    }

    sc = AudioComponentInstanceNew(comp, &unit);
    if(sc != noErr){
        WARN("AudioComponentInstanceNew failed: %x\n", (int)sc);
        return NULL;
    }

    if(dataflow == eCapture){
        UInt32 enableio;

        enableio = 1;
        sc = AudioUnitSetProperty(unit, kAudioOutputUnitProperty_EnableIO,
                kAudioUnitScope_Input, 1, &enableio, sizeof(enableio));
        if(sc != noErr){
            WARN("Couldn't enable I/O on input element: %x\n", (int)sc);
            AudioComponentInstanceDispose(unit);
            return NULL;
        }

        enableio = 0;
        sc = AudioUnitSetProperty(unit, kAudioOutputUnitProperty_EnableIO,
                kAudioUnitScope_Output, 0, &enableio, sizeof(enableio));
        if(sc != noErr){
            WARN("Couldn't disable I/O on output element: %x\n", (int)sc);
            AudioComponentInstanceDispose(unit);
            return NULL;
        }
    }

    if(!(dataflow == eRender && follow_default)){
        sc = AudioUnitSetProperty(unit, kAudioOutputUnitProperty_CurrentDevice,
                kAudioUnitScope_Global, 0, &adevid, sizeof(adevid));
        if(sc != noErr){
            WARN("Couldn't set audio unit device\n");
            AudioComponentInstanceDispose(unit);
            return NULL;
        }
    }

    return unit;
}

static void dump_adesc(const char *aux, AudioStreamBasicDescription *desc)
{
    TRACE("%s: mSampleRate: %f\n", aux, desc->mSampleRate);
    TRACE("%s: mBytesPerPacket: %u\n", aux, (unsigned int)desc->mBytesPerPacket);
    TRACE("%s: mFramesPerPacket: %u\n", aux, (unsigned int)desc->mFramesPerPacket);
    TRACE("%s: mBytesPerFrame: %u\n", aux, (unsigned int)desc->mBytesPerFrame);
    TRACE("%s: mChannelsPerFrame: %u\n", aux, (unsigned int)desc->mChannelsPerFrame);
    TRACE("%s: mBitsPerChannel: %u\n", aux, (unsigned int)desc->mBitsPerChannel);
}

static HRESULT ca_get_audiodesc(AudioStreamBasicDescription *desc,
                                const WAVEFORMATEX *fmt)
{
    const WAVEFORMATEXTENSIBLE *fmtex = (const WAVEFORMATEXTENSIBLE *)fmt;

    desc->mFormatFlags = 0;

    if(fmt->wFormatTag == WAVE_FORMAT_PCM ||
            (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
             IsEqualGUID(&fmtex->SubFormat, &KSDATAFORMAT_SUBTYPE_PCM))){
        desc->mFormatID = kAudioFormatLinearPCM;
        if(fmt->wBitsPerSample > 8)
            desc->mFormatFlags = kAudioFormatFlagIsSignedInteger;
    }else if(fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
            (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
             IsEqualGUID(&fmtex->SubFormat, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT))){
        desc->mFormatID = kAudioFormatLinearPCM;
        desc->mFormatFlags = kAudioFormatFlagIsFloat;
    }else if(fmt->wFormatTag == WAVE_FORMAT_MULAW ||
            (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
             IsEqualGUID(&fmtex->SubFormat, &KSDATAFORMAT_SUBTYPE_MULAW))){
        desc->mFormatID = kAudioFormatULaw;
    }else if(fmt->wFormatTag == WAVE_FORMAT_ALAW ||
            (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
             IsEqualGUID(&fmtex->SubFormat, &KSDATAFORMAT_SUBTYPE_ALAW))){
        desc->mFormatID = kAudioFormatALaw;
    }else
        return AUDCLNT_E_UNSUPPORTED_FORMAT;

    desc->mSampleRate = fmt->nSamplesPerSec;
    desc->mBytesPerPacket = fmt->nBlockAlign;
    desc->mFramesPerPacket = 1;
    desc->mBytesPerFrame = fmt->nBlockAlign;
    desc->mChannelsPerFrame = fmt->nChannels;
    desc->mBitsPerChannel = fmt->wBitsPerSample;
    desc->mReserved = 0;

    return S_OK;
}

static DWORD get_channel_mask(unsigned int channels);

static HRESULT ca_setup_audiounit(EDataFlow dataflow, AudioComponentInstance unit,
                                  const WAVEFORMATEX *fmt, AudioStreamBasicDescription *dev_desc,
                                  AudioConverterRef *converter)
{
    OSStatus sc;
    HRESULT hr;

    if(dataflow == eCapture){
        AudioStreamBasicDescription desc;
        UInt32 size;
        Float64 rate;
        fenv_t fenv;
        BOOL fenv_stored = TRUE;

        hr = ca_get_audiodesc(&desc, fmt);
        if(FAILED(hr))
            return hr;
        dump_adesc("requested", &desc);

        /* input-only units can't perform sample rate conversion, so we have to
         * set up our own AudioConverter to support arbitrary sample rates. */
        size = sizeof(*dev_desc);
        sc = AudioUnitGetProperty(unit, kAudioUnitProperty_StreamFormat,
                                  kAudioUnitScope_Input, 1, dev_desc, &size);
        if(sc != noErr){
            WARN("Couldn't get unit format: %x\n", (int)sc);
            return osstatus_to_hresult(sc);
        }
        dump_adesc("hardware", dev_desc);

        rate = dev_desc->mSampleRate;
        *dev_desc = desc;
        dev_desc->mSampleRate = rate;

        dump_adesc("final", dev_desc);
        sc = AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat,
                                  kAudioUnitScope_Output, 1, dev_desc, sizeof(*dev_desc));
        if(sc != noErr){
            WARN("Couldn't set unit format: %x\n", (int)sc);
            return osstatus_to_hresult(sc);
        }

        /* AudioConverterNew requires divide-by-zero SSE exceptions to be masked */
        if(feholdexcept(&fenv)){
            WARN("Failed to store fenv state\n");
            fenv_stored = FALSE;
        }

        sc = AudioConverterNew(dev_desc, &desc, converter);

        if(fenv_stored && fesetenv(&fenv))
            WARN("Failed to restore fenv state\n");

        if(sc != noErr){
            WARN("Couldn't create audio converter: %x\n", (int)sc);
            return osstatus_to_hresult(sc);
        }
    }else{
        AudioChannelLayout layout;

        hr = ca_get_audiodesc(dev_desc, fmt);
        if(FAILED(hr))
            return hr;

        dump_adesc("final", dev_desc);
        sc = AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat,
                                  kAudioUnitScope_Input, 0, dev_desc, sizeof(*dev_desc));
        if(sc != noErr){
            WARN("Couldn't set format: %x\n", (int)sc);
            return osstatus_to_hresult(sc);
        }

        /* Set channel layout: AudioChannelBitmap and dwChannelMask conveniently have identical positions.
         * Shared mode permits WAVE_FORMAT_EXTENSIBLE with dwChannelMask == 0; fall back to channel count. */
        layout.mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelBitmap;
        layout.mChannelBitmap    = (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE)
            ? ((WAVEFORMATEXTENSIBLE *)fmt)->dwChannelMask
            : 0;
        if (!layout.mChannelBitmap)
            layout.mChannelBitmap = get_channel_mask(fmt->nChannels);
        layout.mNumberChannelDescriptions = 0;

        sc = AudioUnitSetProperty(unit, kAudioUnitProperty_AudioChannelLayout,
                                  kAudioUnitScope_Input, 0, &layout, sizeof(layout));
        if (sc != noErr)
            WARN("Couldn't set channel layout: %d\n", (int)sc);
    }

    return S_OK;
}

static AudioDeviceID dev_id_from_device(const char *device)
{
    AudioDeviceID id;
    CFStringRef uid;
    UInt32 size;
    OSStatus sc;
    const AudioObjectPropertyAddress addr =
    {
        .mScope = kAudioObjectPropertyScopeGlobal,
        .mElement = kAudioObjectPropertyElementMain,
        .mSelector = kAudioHardwarePropertyTranslateUIDToDevice,
    };

    uid = CFStringCreateWithCStringNoCopy(NULL, device, kCFStringEncodingUTF8, kCFAllocatorNull);

    size = sizeof(id);
    sc = AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, sizeof(uid), &uid, &size, &id);
    CFRelease(uid);
    if(sc != noErr){
        WARN("Failed to get device ID for UID %s: %x\n", device, (int)sc);
        return kAudioObjectUnknown;
    }

    if (id == kAudioObjectUnknown)
        WARN("Failed to get device ID for UID %s\n", device);

    return id;
}

static NTSTATUS unix_create_stream(void *args)
{
    struct create_stream_params *params = args;
    struct coreaudio_stream *stream;
    AURenderCallbackStruct input;
    OSStatus sc;
    SIZE_T size;

    params->result = S_OK;

    if (!(stream = calloc(1, sizeof(*stream)))) {
        params->result = E_OUTOFMEMORY;
        return STATUS_SUCCESS;
    }
    pthread_mutex_init(&stream->unit_lock, NULL);

    stream->fmt = clone_format(params->fmt);
    if(!stream->fmt){
        params->result = E_OUTOFMEMORY;
        goto end;
    }
    stream->sample_fmt = ca_sample_format_from_wave(stream->fmt);
    {
        size_t vol_bytes = 0;
        if(ckd_mul(&vol_bytes, (size_t)stream->fmt->nChannels, sizeof(_Atomic float)) ||
           !(stream->channel_volumes = malloc(vol_bytes))){
            params->result = E_OUTOFMEMORY;
            goto end;
        }
        for(UINT32 ch = 0; ch < stream->fmt->nChannels; ++ch)
            atomic_init(&stream->channel_volumes[ch], 1.0f);
        atomic_init(&stream->volume_unity, true);
        atomic_init(&stream->volume_muted, false);
    }

    stream->period = params->period;
    stream->period_frames = muldiv(params->period, stream->fmt->nSamplesPerSec, 10000000);
    stream->dev_id = dev_id_from_device(params->device);
    stream->flow = params->flow;
    stream->flags = params->flags;
    stream->share = params->share;
    /* Track macOS default output dynamically via DefaultOutput AudioUnit when
     * the stream targets the current default render device, so connecting or
     * disconnecting headphones/AirPods re-routes audio seamlessly mid-game. */
    stream->follow_default = (stream->flow == eRender &&
            stream->dev_id != kAudioObjectUnknown &&
            stream->dev_id == get_default_device(eRender));

    stream->bufsize_frames = muldiv(params->duration, stream->fmt->nSamplesPerSec, 10000000);
    if(params->share == AUDCLNT_SHAREMODE_EXCLUSIVE)
        stream->bufsize_frames -= stream->bufsize_frames % stream->period_frames;
    else if(stream->flow == eRender && stream->period_frames){
        /* In shared mode, ensure the ring buffer accommodates CoreAudio's
         * actual HAL I/O buffer size (typically 512 frames @ 48 kHz = 10.67 ms)
         * plus worst-case quantum-granularity slack (~10 ms) and Rosetta/game
         * audio-lock spikes (~45-55 ms during scene loads). With 8 quanta
         * (80 ms = 3840 frames @ 48 kHz, matching DirectSound/GStreamer),
         * worst-case usable headroom is 3840 - 479 - 512 = 2849 frames (~59 ms),
         * absorbing 50 ms spikes with zero underruns. */
        auto hal_frames = ca_query_hal_buffer_frames(ca_stream_live_device(stream),
                eRender, stream->fmt->nSamplesPerSec);
        UINT32 min_frames = 0, hal_min = 0;
        if(!ckd_mul(&min_frames, stream->period_frames, 8u)){
            if(hal_frames && !ckd_mul(&hal_min, hal_frames, 6u) && hal_min > min_frames)
                min_frames = hal_min;
            if(stream->bufsize_frames < min_frames)
                stream->bufsize_frames = min_frames;
        }
    }

    if(!(stream->unit = get_audiounit(stream->flow, stream->dev_id, stream->follow_default))){
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        goto end;
    }

    params->result = ca_setup_audiounit(stream->flow, stream->unit, stream->fmt, &stream->dev_desc, &stream->converter);
    if(FAILED(params->result)) goto end;

    input.inputProcRefCon = stream;
    if(stream->flow == eCapture){
        input.inputProc = ca_capture_cb;
        sc = AudioUnitSetProperty(stream->unit, kAudioOutputUnitProperty_SetInputCallback,
                                  kAudioUnitScope_Output, 1, &input, sizeof(input));
    }else{
        input.inputProc = ca_render_cb;
        sc = AudioUnitSetProperty(stream->unit, kAudioUnitProperty_SetRenderCallback,
                                  kAudioUnitScope_Input, 0, &input, sizeof(input));
    }
    if(sc != noErr){
        WARN("Couldn't set callback: %x\n", (int)sc);
        params->result = osstatus_to_hresult(sc);
        goto end;
    }

    sc = AudioUnitInitialize(stream->unit);
    if(sc != noErr){
        WARN("Couldn't initialize: %x\n", (int)sc);
        params->result = osstatus_to_hresult(sc);
        goto end;
    }

    /* Defer AudioOutputUnitStart() to unix_start() so idle/unstarted streams
     * do not run CoreAudio's RT audio thread continuously. */
    if(semaphore_create(mach_task_self(), &stream->cb_sem, SYNC_POLICY_FIFO, 0) == KERN_SUCCESS)
        stream->cb_sem_valid = TRUE;

    if(ckd_mul(&size, (SIZE_T)stream->bufsize_frames, (SIZE_T)stream->fmt->nBlockAlign)){
        params->result = E_OUTOFMEMORY;
        goto end;
    }
    if(NtAllocateVirtualMemory(GetCurrentProcess(), (void **)&stream->local_buffer, zero_bits,
                               &size, MEM_COMMIT, PAGE_READWRITE)){
        params->result = E_OUTOFMEMORY;
        goto end;
    }
    silence_buffer(stream, stream->local_buffer, stream->bufsize_frames);

    /* Pre-allocate wraparound scratch buffer up front so unix_get_render_buffer
     * and unix_get_capture_buffer never invoke VM syscalls under stream->lock. */
    {
        SIZE_T tmp_size = (SIZE_T)stream->bufsize_frames * (SIZE_T)stream->fmt->nBlockAlign;
        if(NtAllocateVirtualMemory(GetCurrentProcess(), (void **)&stream->tmp_buffer, zero_bits,
                                   &tmp_size, MEM_COMMIT, PAGE_READWRITE)){
            params->result = E_OUTOFMEMORY;
            goto end;
        }
        stream->tmp_buffer_frames = stream->bufsize_frames;
        silence_buffer(stream, stream->tmp_buffer, stream->bufsize_frames);
    }

    if(stream->flow == eCapture){
        stream->cap_bufsize_frames = muldiv(params->duration, stream->dev_desc.mSampleRate, 10000000);
        {
            size_t cap_bytes = 0;
            stream->cap_buffer = ckd_mul(&cap_bytes, (size_t)stream->cap_bufsize_frames,
                    (size_t)stream->fmt->nBlockAlign) ? nullptr : malloc(cap_bytes);
        }
    }

    if(!stream->follow_default && stream->dev_id != kAudioObjectUnknown){
        ca_alive_list_add(stream);
        if(AudioObjectAddPropertyListener(stream->dev_id, &ca_device_alive_addr, ca_device_alive_cb, stream) == noErr)
            stream->alive_listener_added = TRUE;
        else
            ca_alive_list_remove(stream);
    }

    params->result = S_OK;

end:
    if(FAILED(params->result)){
        if(stream->alive_listener_added){
            AudioObjectRemovePropertyListener(stream->dev_id, &ca_device_alive_addr, ca_device_alive_cb, stream);
            ca_alive_list_remove(stream);
        }
        if(stream->converter) AudioConverterDispose(stream->converter);
        if(stream->unit) AudioComponentInstanceDispose(stream->unit);
        if(stream->cb_sem_valid) semaphore_destroy(mach_task_self(), stream->cb_sem);
        pthread_mutex_destroy(&stream->unit_lock);
        free(stream->channel_volumes);
        free(stream->fmt);
        free(stream);
    } else {
        *params->channel_count = params->fmt->nChannels;
        *params->stream = (stream_handle)(UINT_PTR)stream;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS unix_release_stream( void *args )
{
    struct release_stream_params *params = args;
    struct coreaudio_stream *stream = handle_get_stream(params->stream);
    SIZE_T size;

    if(params->timer_thread){
        stream->please_quit = TRUE;
        if(stream->cb_sem_valid) semaphore_signal(stream->cb_sem);
        NtWaitForSingleObject(params->timer_thread, FALSE, NULL);
        NtClose(params->timer_thread);
    }

    if(stream->alive_listener_added){
        AudioObjectRemovePropertyListener(stream->dev_id, &ca_device_alive_addr, ca_device_alive_cb, stream);
        ca_alive_list_remove(stream);
    }

    pthread_mutex_lock(&stream->unit_lock);
    if(stream->unit){
        if(stream->unit_started){
            AudioOutputUnitStop(stream->unit);
            stream->unit_started = FALSE;
        }
        AudioComponentInstanceDispose(stream->unit);
        stream->unit = NULL;
    }
    pthread_mutex_unlock(&stream->unit_lock);
    pthread_mutex_destroy(&stream->unit_lock);
    if(stream->cb_sem_valid)
        semaphore_destroy(mach_task_self(), stream->cb_sem);

    if(stream->converter) AudioConverterDispose(stream->converter);
    free(stream->channel_volumes);
    free(stream->resamp_buffer);
    free(stream->wrap_buffer);
    free(stream->cap_buffer);
    if(stream->local_buffer){
        size = 0;
        NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->local_buffer,
                            &size, MEM_RELEASE);
    }
    if(stream->tmp_buffer){
        size = 0;
        NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->tmp_buffer,
                            &size, MEM_RELEASE);
    }
    free(stream->fmt);
    free(stream);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static UINT ca_channel_layout_to_channel_mask(const AudioChannelLayout *layout)
{
    int i;
    UINT mask = 0;

    for (i = 0; i < layout->mNumberChannelDescriptions; ++i) {
        switch (layout->mChannelDescriptions[i].mChannelLabel) {
            default: FIXME("Unhandled channel 0x%x\n",
                           (unsigned int)layout->mChannelDescriptions[i].mChannelLabel); break;
            case kAudioChannelLabel_Unknown: break;
            case kAudioChannelLabel_Left: mask |= SPEAKER_FRONT_LEFT; break;
            case kAudioChannelLabel_Mono:
            case kAudioChannelLabel_Center: mask |= SPEAKER_FRONT_CENTER; break;
            case kAudioChannelLabel_Right: mask |= SPEAKER_FRONT_RIGHT; break;
            case kAudioChannelLabel_LeftSurround: mask |= SPEAKER_BACK_LEFT; break;
            case kAudioChannelLabel_CenterSurround: mask |= SPEAKER_BACK_CENTER; break;
            case kAudioChannelLabel_RightSurround: mask |= SPEAKER_BACK_RIGHT; break;
            case kAudioChannelLabel_LFEScreen: mask |= SPEAKER_LOW_FREQUENCY; break;
            case kAudioChannelLabel_LeftSurroundDirect: mask |= SPEAKER_SIDE_LEFT; break;
            case kAudioChannelLabel_RightSurroundDirect: mask |= SPEAKER_SIDE_RIGHT; break;
            case kAudioChannelLabel_TopCenterSurround: mask |= SPEAKER_TOP_CENTER; break;
            case kAudioChannelLabel_VerticalHeightLeft: mask |= SPEAKER_TOP_FRONT_LEFT; break;
            case kAudioChannelLabel_VerticalHeightCenter: mask |= SPEAKER_TOP_FRONT_CENTER; break;
            case kAudioChannelLabel_VerticalHeightRight: mask |= SPEAKER_TOP_FRONT_RIGHT; break;
            case kAudioChannelLabel_TopBackLeft: mask |= SPEAKER_TOP_BACK_LEFT; break;
            case kAudioChannelLabel_TopBackCenter: mask |= SPEAKER_TOP_BACK_CENTER; break;
            case kAudioChannelLabel_TopBackRight: mask |= SPEAKER_TOP_BACK_RIGHT; break;
            case kAudioChannelLabel_LeftCenter: mask |= SPEAKER_FRONT_LEFT_OF_CENTER; break;
            case kAudioChannelLabel_RightCenter: mask |= SPEAKER_FRONT_RIGHT_OF_CENTER; break;
        }
    }

    return mask;
}

/* For most hardware on Windows, users must choose a configuration with an even
 * number of channels (stereo, quad, 5.1, 7.1). Users can then disable
 * channels, but those channels are still reported to applications from
 * GetMixFormat! Some applications behave badly if given an odd number of
 * channels (e.g. 2.1).  Here, we find the nearest configuration that Windows
 * would report for a given channel layout. */
static void convert_channel_layout(const AudioChannelLayout *ca_layout, WAVEFORMATEXTENSIBLE *fmt)
{
    UINT ca_mask = ca_channel_layout_to_channel_mask(ca_layout);

    TRACE("Got channel mask for CA: 0x%x\n", ca_mask);

    if (ca_layout->mNumberChannelDescriptions == 1)
    {
        fmt->Format.nChannels = 1;
        fmt->dwChannelMask = ca_mask;
        return;
    }

    /* compare against known configurations and find smallest configuration
     * which is a superset of the given speakers */

    if (ca_layout->mNumberChannelDescriptions <= 2 &&
            (ca_mask & ~KSAUDIO_SPEAKER_STEREO) == 0)
    {
        fmt->Format.nChannels = 2;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_STEREO;
        return;
    }

    if (ca_layout->mNumberChannelDescriptions <= 4 &&
            (ca_mask & ~KSAUDIO_SPEAKER_QUAD) == 0)
    {
        fmt->Format.nChannels = 4;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_QUAD;
        return;
    }

    if (ca_layout->mNumberChannelDescriptions <= 4 &&
            (ca_mask & ~KSAUDIO_SPEAKER_SURROUND) == 0)
    {
        fmt->Format.nChannels = 4;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_SURROUND;
        return;
    }

    if (ca_layout->mNumberChannelDescriptions <= 6 &&
            (ca_mask & ~KSAUDIO_SPEAKER_5POINT1) == 0)
    {
        fmt->Format.nChannels = 6;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_5POINT1;
        return;
    }

    if (ca_layout->mNumberChannelDescriptions <= 6 &&
            (ca_mask & ~KSAUDIO_SPEAKER_5POINT1_SURROUND) == 0)
    {
        fmt->Format.nChannels = 6;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_5POINT1_SURROUND;
        return;
    }

    if (ca_layout->mNumberChannelDescriptions <= 8 &&
            (ca_mask & ~KSAUDIO_SPEAKER_7POINT1) == 0)
    {
        fmt->Format.nChannels = 8;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_7POINT1;
        return;
    }

    if (ca_layout->mNumberChannelDescriptions <= 8 &&
            (ca_mask & ~KSAUDIO_SPEAKER_7POINT1_SURROUND) == 0)
    {
        fmt->Format.nChannels = 8;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_7POINT1_SURROUND;
        return;
    }

    /* oddball format, report truthfully */
    fmt->Format.nChannels = ca_layout->mNumberChannelDescriptions;
    fmt->dwChannelMask = ca_mask;
}

static DWORD get_channel_mask(unsigned int channels)
{
    switch(channels){
    case 0:
        return 0;
    case 1:
        return KSAUDIO_SPEAKER_MONO;
    case 2:
        return KSAUDIO_SPEAKER_STEREO;
    case 3:
        return KSAUDIO_SPEAKER_STEREO | SPEAKER_LOW_FREQUENCY;
    case 4:
        return KSAUDIO_SPEAKER_QUAD;    /* not _SURROUND */
    case 5:
        return KSAUDIO_SPEAKER_QUAD | SPEAKER_LOW_FREQUENCY;
    case 6:
        return KSAUDIO_SPEAKER_5POINT1; /* not 5POINT1_SURROUND */
    case 7:
        return KSAUDIO_SPEAKER_5POINT1 | SPEAKER_BACK_CENTER;
    case 8:
        return KSAUDIO_SPEAKER_7POINT1_SURROUND; /* Vista deprecates 7POINT1 */
    }
    FIXME("Unknown speaker configuration: %u\n", channels);
    return 0;
}

[[nodiscard]] static HRESULT get_device_channel_layout(AudioDeviceID dev_id, EDataFlow flow, WAVEFORMATEXTENSIBLE *fmt)
{
    AudioObjectPropertyAddress addr;
    AudioChannelLayout *layout;
    AudioBufferList *buffers;
    UInt32 size;
    OSStatus sc;
    int i;

    fmt->Format.nChannels = 0;
    fmt->dwChannelMask = 0;

    addr.mScope = get_scope(flow);
    addr.mElement = 0;
    addr.mSelector = kAudioDevicePropertyPreferredChannelLayout;

    sc = AudioObjectGetPropertyDataSize(dev_id, &addr, 0, NULL, &size);
    if(sc == noErr){
        layout = malloc(size);
        if(layout){
            sc = AudioObjectGetPropertyData(dev_id, &addr, 0, NULL, &size, layout);
            if(sc == noErr){
                TRACE("Got channel layout: {tag: 0x%x, bitmap: 0x%x, num_descs: %u}\n",
                      (unsigned int)layout->mChannelLayoutTag, (unsigned int)layout->mChannelBitmap,
                      (unsigned int)layout->mNumberChannelDescriptions);

                if(layout->mChannelLayoutTag == kAudioChannelLayoutTag_UseChannelDescriptions){
                    convert_channel_layout(layout, fmt);
                }else if(layout->mChannelLayoutTag == kAudioChannelLayoutTag_UseChannelBitmap){
                    unsigned int nch = (unsigned int)__builtin_popcount(layout->mChannelBitmap);
                    fmt->Format.nChannels = nch;
                    fmt->dwChannelMask = layout->mChannelBitmap;
                }else{
                    unsigned int nch = AudioChannelLayoutTag_GetNumberOfChannels(layout->mChannelLayoutTag);
                    switch(layout->mChannelLayoutTag){
                    case kAudioChannelLayoutTag_Mono:
                        fmt->Format.nChannels = 1;
                        fmt->dwChannelMask = KSAUDIO_SPEAKER_MONO;
                        break;
                    case kAudioChannelLayoutTag_Stereo:
                    case kAudioChannelLayoutTag_StereoHeadphones:
                    case kAudioChannelLayoutTag_Binaural:
                        fmt->Format.nChannels = 2;
                        fmt->dwChannelMask = KSAUDIO_SPEAKER_STEREO;
                        break;
                    case kAudioChannelLayoutTag_Quadraphonic:
                        fmt->Format.nChannels = 4;
                        fmt->dwChannelMask = KSAUDIO_SPEAKER_QUAD;
                        break;
                    case kAudioChannelLayoutTag_MPEG_5_1_A:
                    case kAudioChannelLayoutTag_MPEG_5_1_B:
                    case kAudioChannelLayoutTag_MPEG_5_1_C:
                    case kAudioChannelLayoutTag_MPEG_5_1_D:
                        fmt->Format.nChannels = 6;
                        fmt->dwChannelMask = KSAUDIO_SPEAKER_5POINT1_SURROUND;
                        break;
                    case kAudioChannelLayoutTag_MPEG_7_1_A:
                    case kAudioChannelLayoutTag_MPEG_7_1_B:
                    case kAudioChannelLayoutTag_MPEG_7_1_C:
                        fmt->Format.nChannels = 8;
                        fmt->dwChannelMask = KSAUDIO_SPEAKER_7POINT1_SURROUND;
                        break;
                    default:
                        if(nch > 0 && nch <= 8){
                            fmt->Format.nChannels = nch;
                            fmt->dwChannelMask = get_channel_mask(nch);
                        }else{
                            WARN("Haven't implemented support for this layout tag: 0x%x, guessing at layout\n",
                                 (unsigned int)layout->mChannelLayoutTag);
                            fmt->Format.nChannels = 0;
                        }
                        break;
                    }
                }
            }else{
                TRACE("Unable to get _PreferredChannelLayout property: %x, guessing at layout\n", (int)sc);
                fmt->Format.nChannels = 0;
            }
            free(layout);
        }
    }else{
        TRACE("Unable to get size for _PreferredChannelLayout property: %x, guessing at layout\n", (int)sc);
        fmt->Format.nChannels = 0;
    }

    if(fmt->Format.nChannels == 0){
        addr.mScope = get_scope(flow);
        addr.mElement = 0;
        addr.mSelector = kAudioDevicePropertyStreamConfiguration;

        sc = AudioObjectGetPropertyDataSize(dev_id, &addr, 0, NULL, &size);
        if(sc != noErr){
            WARN("Unable to get size for _StreamConfiguration property: %x\n", (int)sc);
            return osstatus_to_hresult(sc);
        }

        buffers = malloc(size);
        if(!buffers)
            return E_OUTOFMEMORY;

        sc = AudioObjectGetPropertyData(dev_id, &addr, 0, NULL, &size, buffers);
        if(sc != noErr){
            free(buffers);
            WARN("Unable to get _StreamConfiguration property: %x\n", (int)sc);
            return osstatus_to_hresult(sc);
        }

        for(i = 0; i < buffers->mNumberBuffers; ++i)
            fmt->Format.nChannels += buffers->mBuffers[i].mNumberChannels;

        free(buffers);

        fmt->dwChannelMask = get_channel_mask(fmt->Format.nChannels);
    }

    return S_OK;
}

static NTSTATUS unix_get_mix_format(void *args)
{
    struct get_mix_format_params *params = args;
    AudioObjectPropertyAddress addr;
    Float64 rate;
    UInt32 size;
    OSStatus sc;
    HRESULT hr;
    const AudioDeviceID dev_id = dev_id_from_device(params->device);

    params->fmt->Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;

    hr = get_device_channel_layout(dev_id, params->flow, params->fmt);
    if(FAILED(hr)){
        params->result = hr;
        return STATUS_SUCCESS;
    }

    addr.mScope = get_scope(params->flow);
    addr.mElement = 0;
    addr.mSelector = kAudioDevicePropertyNominalSampleRate;
    size = sizeof(Float64);
    sc = AudioObjectGetPropertyData(dev_id, &addr, 0, NULL, &size, &rate);
    if(sc != noErr){
        WARN("Unable to get _NominalSampleRate property: %x\n", (int)sc);
        params->result = osstatus_to_hresult(sc);
        return STATUS_SUCCESS;
    }
    params->fmt->Format.nSamplesPerSec = rate;

    params->fmt->Format.wBitsPerSample = 32;
    params->fmt->SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;

    params->fmt->Format.nBlockAlign = (params->fmt->Format.wBitsPerSample *
                                       params->fmt->Format.nChannels) / 8;
    params->fmt->Format.nAvgBytesPerSec = params->fmt->Format.nSamplesPerSec *
        params->fmt->Format.nBlockAlign;

    params->fmt->Samples.wValidBitsPerSample = params->fmt->Format.wBitsPerSample;
    params->fmt->Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS unix_is_format_supported(void *args)
{
    struct is_format_supported_params *params = args;
    AudioStreamBasicDescription dev_desc;
    AudioConverterRef converter;
    AudioComponentInstance unit;
    const AudioDeviceID dev_id = dev_id_from_device(params->device);

    unit = get_audiounit(params->flow, dev_id, FALSE);

    converter = NULL;
    params->result = ca_setup_audiounit(params->flow, unit, params->fmt_in, &dev_desc, &converter);
    AudioComponentInstanceDispose(unit);
    if(converter) AudioConverterDispose(converter);

    return STATUS_SUCCESS;
}

static NTSTATUS unix_get_device_period(void *args)
{
    struct get_device_period_params *params = args;

    if (params->def_period)
        *params->def_period = def_period;
    if (params->min_period)
        *params->min_period = min_period;

    params->result = S_OK;

    return STATUS_SUCCESS;
}

static UINT buf_ptr_diff(UINT left, UINT right, UINT bufsize)
{
    if(left <= right)
        return right - left;
    return bufsize - (left - right);
}

/* place data from cap_buffer into provided AudioBufferList */
static OSStatus feed_cb(AudioConverterRef converter, UInt32 *nframes, AudioBufferList *data,
                        AudioStreamPacketDescription **packets, void *user)
{
    struct coreaudio_stream *stream = user;

    *nframes = min(*nframes, stream->cap_held_frames);
    if(!*nframes){
        data->mBuffers[0].mData = NULL;
        data->mBuffers[0].mDataByteSize = 0;
        data->mBuffers[0].mNumberChannels = stream->fmt->nChannels;
        return noErr;
    }

    data->mBuffers[0].mDataByteSize = *nframes * stream->fmt->nBlockAlign;
    data->mBuffers[0].mNumberChannels = stream->fmt->nChannels;

    if(stream->cap_offs_frames + *nframes > stream->cap_bufsize_frames){
        UINT32 chunk_frames = stream->cap_bufsize_frames - stream->cap_offs_frames;

        if(stream->wrap_bufsize_frames < *nframes){
            free(stream->wrap_buffer);
            stream->wrap_buffer = malloc(data->mBuffers[0].mDataByteSize);
            stream->wrap_bufsize_frames = *nframes;
        }

        memcpy(stream->wrap_buffer, stream->cap_buffer + stream->cap_offs_frames * stream->fmt->nBlockAlign,
               chunk_frames * stream->fmt->nBlockAlign);
        memcpy(stream->wrap_buffer + chunk_frames * stream->fmt->nBlockAlign, stream->cap_buffer,
               (*nframes - chunk_frames) * stream->fmt->nBlockAlign);

        data->mBuffers[0].mData = stream->wrap_buffer;
    }else
        data->mBuffers[0].mData = stream->cap_buffer + stream->cap_offs_frames * stream->fmt->nBlockAlign;

    stream->cap_offs_frames += *nframes;
    stream->cap_offs_frames %= stream->cap_bufsize_frames;
    stream->cap_held_frames -= *nframes;

    if(packets)
        *packets = NULL;

    return noErr;
}

static void capture_resample(struct coreaudio_stream *stream)
{
    UINT32 resamp_period_frames = muldiv(stream->period_frames, stream->dev_desc.mSampleRate,
                                         stream->fmt->nSamplesPerSec);
    OSStatus sc;

    /* the resampling process often needs more source frames than we'd
     * guess from a straight conversion using the sample rate ratio. so
     * only convert if we have extra source data. */
    while(stream->cap_held_frames > resamp_period_frames * 2){
        AudioBufferList converted_list;
        UInt32 wanted_frames = stream->period_frames;

        converted_list.mNumberBuffers = 1;
        converted_list.mBuffers[0].mNumberChannels = stream->fmt->nChannels;
        converted_list.mBuffers[0].mDataByteSize = wanted_frames * stream->fmt->nBlockAlign;

        if(stream->resamp_bufsize_frames < wanted_frames){
            free(stream->resamp_buffer);
            stream->resamp_buffer = malloc(converted_list.mBuffers[0].mDataByteSize);
            stream->resamp_bufsize_frames = wanted_frames;
        }

        converted_list.mBuffers[0].mData = stream->resamp_buffer;

        sc = AudioConverterFillComplexBuffer(stream->converter, feed_cb,
                                             stream, &wanted_frames, &converted_list, NULL);
        if(sc != noErr){
            WARN("AudioConverterFillComplexBuffer failed: %x\n", (int)sc);
            break;
        }

        ca_wrap_buffer(stream->local_buffer,
                       stream->wri_offs_frames * stream->fmt->nBlockAlign,
                       stream->bufsize_frames * stream->fmt->nBlockAlign,
                       stream->resamp_buffer, wanted_frames * stream->fmt->nBlockAlign);

        stream->wri_offs_frames += wanted_frames;
        stream->wri_offs_frames %= stream->bufsize_frames;
        if(stream->held_frames + wanted_frames > stream->bufsize_frames){
            stream->lcl_offs_frames += buf_ptr_diff(stream->lcl_offs_frames, stream->wri_offs_frames,
                                                    stream->bufsize_frames);
            stream->lcl_offs_frames %= stream->bufsize_frames;
            stream->held_frames = stream->bufsize_frames;
        }else
            stream->held_frames += wanted_frames;
    }
}

static NTSTATUS unix_get_buffer_size(void *args)
{
    struct get_buffer_size_params *params = args;
    struct coreaudio_stream *stream = handle_get_stream(params->stream);

    os_unfair_lock_lock(&stream->lock);
    *params->frames = stream->bufsize_frames;
    os_unfair_lock_unlock(&stream->lock);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static HRESULT ca_get_max_stream_latency(AudioDeviceID dev_id, EDataFlow flow, UInt32 *max)
{
    AudioObjectPropertyAddress addr;
    AudioStreamID *ids;
    UInt32 size;
    OSStatus sc;
    int nstreams, i;

    addr.mScope = get_scope(flow);
    addr.mElement = 0;
    addr.mSelector = kAudioDevicePropertyStreams;

    sc = AudioObjectGetPropertyDataSize(dev_id, &addr, 0, NULL, &size);
    if(sc != noErr){
        WARN("Unable to get size for _Streams property: %x\n", (int)sc);
        return osstatus_to_hresult(sc);
    }

    ids = malloc(size);
    if(!ids)
        return E_OUTOFMEMORY;

    sc = AudioObjectGetPropertyData(dev_id, &addr, 0, NULL, &size, ids);
    if(sc != noErr){
        WARN("Unable to get _Streams property: %x\n", (int)sc);
        free(ids);
        return osstatus_to_hresult(sc);
    }

    nstreams = size / sizeof(AudioStreamID);
    *max = 0;

    addr.mSelector = kAudioStreamPropertyLatency;
    for(i = 0; i < nstreams; ++i){
        UInt32 latency;

        size = sizeof(latency);
        sc = AudioObjectGetPropertyData(ids[i], &addr, 0, NULL, &size, &latency);
        if(sc != noErr){
            WARN("Unable to get _Latency property: %x\n", (int)sc);
            continue;
        }

        if(latency > *max)
            *max = latency;
    }

    free(ids);

    return S_OK;
}

static NTSTATUS unix_get_latency(void *args)
{
    struct get_latency_params *params = args;
    struct coreaudio_stream *stream = handle_get_stream(params->stream);
    AudioDeviceID dev_id;
    BOOL follow_default;
    EDataFlow flow;
    DWORD sample_rate;
    REFERENCE_TIME period;
    UInt32 latency, stream_latency, size;
    AudioObjectPropertyAddress addr;
    OSStatus sc;

    os_unfair_lock_lock(&stream->lock);

    if(stream->invalidated){
        os_unfair_lock_unlock(&stream->lock);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }

    dev_id = stream->dev_id;
    follow_default = stream->follow_default;
    flow = stream->flow;
    sample_rate = stream->fmt->nSamplesPerSec;
    period = stream->period;

    /* Drop real-time stream->lock before synchronous CoreAudio HAL IPC so
     * RT IOProc callbacks never block on coreaudiod or invert HAL lock order. */
    os_unfair_lock_unlock(&stream->lock);

    if(follow_default){
        AudioDeviceID live_def = get_default_device(eRender);
        if(live_def != kAudioObjectUnknown) dev_id = live_def;
    }

    addr.mScope = get_scope(flow);
    addr.mSelector = kAudioDevicePropertyLatency;
    addr.mElement = 0;

    size = sizeof(latency);
    sc = AudioObjectGetPropertyData(dev_id, &addr, 0, NULL, &size, &latency);
    if(sc != noErr){
        WARN("Couldn't get _Latency property: %x\n", (int)sc);
        params->result = osstatus_to_hresult(sc);
        return STATUS_SUCCESS;
    }

    params->result = ca_get_max_stream_latency(dev_id, flow, &stream_latency);
    if(FAILED(params->result))
        return STATUS_SUCCESS;

    latency += stream_latency;
    /* pretend we process audio in Period chunks, so max latency includes
     * the period time */
    *params->latency = muldiv(latency, 10000000, sample_rate) + period;

    params->result = S_OK;
    return STATUS_SUCCESS;
}

static UINT32 get_current_padding_nolock(struct coreaudio_stream *stream)
{
    if(stream->flow == eRender){
        UINT64 w = atomic_load_explicit(&stream->render_write_frames, memory_order_relaxed);
        UINT64 r = atomic_load_explicit(&stream->render_read_frames, memory_order_acquire);
        return (w >= r) ? (UINT32)(w - r) : 0;
    }
    capture_resample(stream);
    return stream->held_frames;
}

static NTSTATUS unix_get_current_padding(void *args)
{
    struct get_current_padding_params *params = args;
    struct coreaudio_stream *stream = handle_get_stream(params->stream);

    os_unfair_lock_lock(&stream->lock);
    if(stream->invalidated){
        os_unfair_lock_unlock(&stream->lock);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }
    *params->padding = get_current_padding_nolock(stream);
    os_unfair_lock_unlock(&stream->lock);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS unix_start(void *args)
{
    struct start_params *params = args;
    struct coreaudio_stream *stream = handle_get_stream(params->stream);
    BOOL need_start = FALSE, wake_timer = FALSE;
    OSStatus sc;

    pthread_mutex_lock(&stream->unit_lock);
    os_unfair_lock_lock(&stream->lock);

    if(stream->invalidated)
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
    else if((stream->flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) && !stream->event)
        params->result = AUDCLNT_E_EVENTHANDLE_NOT_SET;
    else if(stream->playing)
        params->result = AUDCLNT_E_NOT_STOPPED;
    else{
        stream->playing = TRUE;
        stream->cb_frames_accum = 0;
        stream->underrun_fade_in = FALSE;
        need_start = !stream->unit_started;
        if(stream->event && stream->cb_sem_valid && !stream->cb_pending){
            stream->cb_pending = TRUE;
            wake_timer = TRUE;
        }
        params->result = S_OK;
    }

    os_unfair_lock_unlock(&stream->lock);

    if(params->result == S_OK && need_start){
        sc = AudioOutputUnitStart(stream->unit);
        if(sc != noErr){
            WARN("Unit failed to start: %x\n", (int)sc);
            os_unfair_lock_lock(&stream->lock);
            stream->playing = FALSE;
            os_unfair_lock_unlock(&stream->lock);
            pthread_mutex_unlock(&stream->unit_lock);
            params->result = osstatus_to_hresult(sc);
            return STATUS_SUCCESS;
        }
        os_unfair_lock_lock(&stream->lock);
        stream->unit_started = TRUE;
        os_unfair_lock_unlock(&stream->lock);
    }
    pthread_mutex_unlock(&stream->unit_lock);

    if(params->result == S_OK && wake_timer)
        semaphore_signal(stream->cb_sem);

    return STATUS_SUCCESS;
}

static NTSTATUS unix_stop(void *args)
{
    struct stop_params *params = args;
    struct coreaudio_stream *stream = handle_get_stream(params->stream);
    BOOL need_stop = FALSE, wake_timer = FALSE;

    pthread_mutex_lock(&stream->unit_lock);
    os_unfair_lock_lock(&stream->lock);

    if(!stream->playing)
        params->result = S_FALSE;
    else{
        stream->playing = FALSE;
        need_stop = stream->unit_started;
        if(stream->event && stream->cb_sem_valid && !stream->cb_pending){
            stream->cb_pending = TRUE;
            wake_timer = TRUE;
        }
        params->result = S_OK;
    }

    os_unfair_lock_unlock(&stream->lock);

    if(need_stop){
        AudioOutputUnitStop(stream->unit);
        os_unfair_lock_lock(&stream->lock);
        stream->unit_started = FALSE;
        os_unfair_lock_unlock(&stream->lock);
    }
    pthread_mutex_unlock(&stream->unit_lock);

    if(wake_timer)
        semaphore_signal(stream->cb_sem);

    return STATUS_SUCCESS;
}

static NTSTATUS unix_reset(void *args)
{
    struct reset_params *params = args;
    struct coreaudio_stream *stream = handle_get_stream(params->stream);

    os_unfair_lock_lock(&stream->lock);

    if(stream->playing)
        params->result = AUDCLNT_E_NOT_STOPPED;
    else if(stream->getbuf_last)
        params->result = AUDCLNT_E_BUFFER_OPERATION_PENDING;
    else{
        if(stream->flow == eRender){
            stream->written_frames = 0;
            atomic_store_explicit(&stream->render_read_frames, 0, memory_order_release);
            atomic_store_explicit(&stream->render_write_frames, 0, memory_order_release);
        }else
            stream->written_frames += stream->held_frames;
        stream->held_frames = 0;
        stream->lcl_offs_frames = 0;
        stream->wri_offs_frames = 0;
        stream->cap_offs_frames = 0;
        stream->cap_held_frames = 0;
        atomic_store_explicit(&stream->cb_frames_accum, 0, memory_order_release);
        atomic_store_explicit(&stream->cb_pending, FALSE, memory_order_release);
        stream->underrun_fade_in = FALSE;
        params->result = S_OK;
    }

    os_unfair_lock_unlock(&stream->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS unix_timer_loop(void *args)
{
    struct timer_loop_params *params = args;
    struct coreaudio_stream *stream = handle_get_stream(params->stream);

    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

    if(stream->cb_sem_valid){
        /* While playing, drive WASAPI buffer events from CoreAudio's RT
         * callback Mach semaphore so cadence stays locked to hardware without
         * timer drift. Join the stream's CoreAudio HAL AudioWorkgroup so the
         * wakeup thread schedules inside the same RT deadline budget as the
         * HAL I/O thread on Apple Silicon. When stopped (after Stop()/Reset()),
         * keep the AudioUnit stopped but continue delivering periodic WASAPI
         * events on semaphore timeout until Release(), matching Windows WASAPI. */
        LONGLONG idle_ns = (LONGLONG)stream->period * 100; /* 100ns -> ns */
        LONGLONG play_ns = idle_ns * 2;
        mach_timespec_t ts_idle, ts_play;
        BOOL wg_attempted = FALSE;

        if(idle_ns <   2'000'000LL) idle_ns =   2'000'000LL;
        if(idle_ns > 100'000'000LL) idle_ns = 100'000'000LL;
        if(play_ns <  50'000'000LL) play_ns =  50'000'000LL;
        if(play_ns > 100'000'000LL) play_ns = 100'000'000LL;

        ts_idle.tv_sec = (unsigned int)(idle_ns / 1'000'000'000LL);
        ts_idle.tv_nsec = (clock_res_t)(idle_ns % 1'000'000'000LL);
        ts_play.tv_sec = (unsigned int)(play_ns / 1'000'000'000LL);
        ts_play.tv_nsec = (clock_res_t)(play_ns % 1'000'000'000LL);

        while(!stream->please_quit){
            BOOL is_playing, is_started;
            kern_return_t kr;
            BOOL should_signal = FALSE;
            BOOL check_unit = FALSE;

            os_unfair_lock_lock(&stream->lock);
            is_playing = stream->playing;
            is_started = stream->playing && stream->unit_started;
            os_unfair_lock_unlock(&stream->lock);

            if(is_started && !wg_attempted){
                wg_attempted = TRUE;
                ca_thread_join_workgroup(stream, true);
            }

            kr = semaphore_timedwait(stream->cb_sem, is_playing ? ts_play : ts_idle);

            if(stream->please_quit) break;

            os_unfair_lock_lock(&stream->lock);
            atomic_store_explicit(&stream->cb_pending, FALSE, memory_order_release);
            if(atomic_load_explicit(&stream->event, memory_order_acquire)){
                if(atomic_load_explicit(&stream->playing, memory_order_acquire)){
                    if(kr == KERN_SUCCESS){
                        if(stream->flow == eRender && stream->period_frames){
                            UINT32 cur = atomic_load_explicit(&stream->cb_frames_accum, memory_order_acquire);
                            while(cur >= stream->period_frames &&
                                  !atomic_compare_exchange_weak_explicit(&stream->cb_frames_accum, &cur,
                                                                         cur - stream->period_frames,
                                                                         memory_order_acq_rel, memory_order_relaxed))
                                ;
                        }
                        should_signal = TRUE;
                    }else if(kr == KERN_OPERATION_TIMED_OUT ||
                             atomic_load_explicit(&stream->invalidated, memory_order_acquire)){
                        should_signal = TRUE;
                    }
                    if(kr == KERN_OPERATION_TIMED_OUT &&
                       !atomic_load_explicit(&stream->invalidated, memory_order_acquire))
                        check_unit = TRUE;
                }else{
                    if(kr == KERN_OPERATION_TIMED_OUT ||
                       atomic_load_explicit(&stream->invalidated, memory_order_acquire))
                        should_signal = TRUE;
                }
            }
            os_unfair_lock_unlock(&stream->lock);

            if(check_unit && !stream->please_quit){
                /* Self-heal if CoreAudio stopped the AudioUnit during a HAL route change. */
                pthread_mutex_lock(&stream->unit_lock);
                os_unfair_lock_lock(&stream->lock);
                is_playing = stream->playing && !stream->invalidated && stream->unit != NULL;
                os_unfair_lock_unlock(&stream->lock);
                if(is_playing){
                    UInt32 running = 0, sz = sizeof(running);
                    if(AudioUnitGetProperty(stream->unit, kAudioOutputUnitProperty_IsRunning,
                                            kAudioUnitScope_Global, 0, &running, &sz) == noErr && !running){
                        WARN("CoreAudio unit stopped while stream playing; restarting\n");
                        if(AudioOutputUnitStart(stream->unit) == noErr){
                            os_unfair_lock_lock(&stream->lock);
                            stream->unit_started = TRUE;
                            os_unfair_lock_unlock(&stream->lock);
                        }
                    }
                }
                pthread_mutex_unlock(&stream->unit_lock);
            }

            if(should_signal)
                NtSetEvent(stream->event, NULL);
        }

        if(wg_attempted)
            ca_thread_leave_workgroup();
        return STATUS_SUCCESS;
    }

    {
        LARGE_INTEGER delay, next, last;
        int adjust;

        delay.QuadPart = -stream->period;
        NtQueryPerformanceCounter(&last, NULL);
        next.QuadPart = last.QuadPart + stream->period;

        while(!stream->please_quit){
            NtSetEvent(stream->event, NULL);
            NtDelayExecution(FALSE, &delay);
            NtQueryPerformanceCounter(&last, NULL);

            adjust = next.QuadPart - last.QuadPart;
            if(adjust > stream->period / 2)
                adjust = stream->period / 2;
            else if(adjust < -stream->period / 2)
                adjust = -stream->period / 2;

            delay.QuadPart = -(stream->period + adjust);
            next.QuadPart += stream->period;
        }
    }

    return STATUS_SUCCESS;
}

static NTSTATUS unix_get_render_buffer(void *args)
{
    struct get_render_buffer_params *params = args;
    struct coreaudio_stream *stream = handle_get_stream(params->stream);
    SIZE_T size;
    UINT32 pad;

    ca_thread_join_workgroup(stream, stream->flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK);

    os_unfair_lock_lock(&stream->lock);

    if(stream->invalidated){
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        goto end;
    }

    pad = get_current_padding_nolock(stream);

    if(stream->getbuf_last){
        params->result = AUDCLNT_E_OUT_OF_ORDER;
        goto end;
    }
    if(!params->frames){
        params->result = S_OK;
        goto end;
    }
    if(pad + params->frames > stream->bufsize_frames){
        params->result = AUDCLNT_E_BUFFER_TOO_LARGE;
        goto end;
    }

    if(stream->wri_offs_frames + params->frames > stream->bufsize_frames){
        if(stream->tmp_buffer_frames < params->frames){
            if(stream->tmp_buffer){
                size = 0;
                NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->tmp_buffer,
                                    &size, MEM_RELEASE);
                stream->tmp_buffer = NULL;
            }
            size = params->frames * stream->fmt->nBlockAlign;
            if(NtAllocateVirtualMemory(GetCurrentProcess(), (void **)&stream->tmp_buffer, zero_bits,
                                       &size, MEM_COMMIT, PAGE_READWRITE)){
                stream->tmp_buffer_frames = 0;
                params->result = E_OUTOFMEMORY;
                goto end;
            }
            stream->tmp_buffer_frames = params->frames;
        }
        *params->data = stream->tmp_buffer;
        stream->getbuf_last = -params->frames;
    }else{
        *params->data = stream->local_buffer + stream->wri_offs_frames * stream->fmt->nBlockAlign;
        stream->getbuf_last = params->frames;
    }

    params->result = S_OK;

end:
    os_unfair_lock_unlock(&stream->lock);

    if(params->result == S_OK && params->frames)
        silence_buffer(stream, *params->data, params->frames);

    return STATUS_SUCCESS;
}

static NTSTATUS unix_release_render_buffer(void *args)
{
    struct release_render_buffer_params *params = args;
    struct coreaudio_stream *stream = handle_get_stream(params->stream);
    BYTE *buffer;
    BOOL wake_next = FALSE;

    os_unfair_lock_lock(&stream->lock);

    if(stream->invalidated)
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
    else if(!params->written_frames){
        stream->getbuf_last = 0;
        params->result = S_OK;
    }else if(!stream->getbuf_last)
        params->result = AUDCLNT_E_OUT_OF_ORDER;
    else if(params->written_frames > (stream->getbuf_last >= 0 ? stream->getbuf_last : -stream->getbuf_last))
        params->result = AUDCLNT_E_INVALID_SIZE;
    else{
        if(stream->getbuf_last >= 0)
            buffer = stream->local_buffer + stream->wri_offs_frames * stream->fmt->nBlockAlign;
        else
            buffer = stream->tmp_buffer;

        if(params->flags & AUDCLNT_BUFFERFLAGS_SILENT)
            silence_buffer(stream, buffer, params->written_frames);

        if(stream->getbuf_last < 0)
            ca_wrap_buffer(stream->local_buffer,
                           stream->wri_offs_frames * stream->fmt->nBlockAlign,
                           stream->bufsize_frames * stream->fmt->nBlockAlign,
                           buffer, params->written_frames * stream->fmt->nBlockAlign);

        stream->wri_offs_frames += params->written_frames;
        stream->wri_offs_frames %= stream->bufsize_frames;
        stream->written_frames += params->written_frames;
        stream->getbuf_last = 0;

        UINT64 new_w = atomic_load_explicit(&stream->render_write_frames, memory_order_relaxed) + params->written_frames;
        atomic_store_explicit(&stream->render_write_frames, new_w, memory_order_release);

        /* If HAL consumed more than one period (e.g. 512 vs 480 accumulated or
         * 1024-frame Bluetooth buffer), immediately schedule the next event wakeup
         * now that this period has been written (avoiding auto-reset coalescing). */
        if(atomic_load_explicit(&stream->playing, memory_order_acquire) &&
           stream->cb_sem_valid && atomic_load_explicit(&stream->event, memory_order_acquire) &&
           stream->period_frames){
            UINT64 r = atomic_load_explicit(&stream->render_read_frames, memory_order_acquire);
            UINT32 held = (new_w >= r) ? (UINT32)(new_w - r) : 0;
            UINT32 accum = atomic_load_explicit(&stream->cb_frames_accum, memory_order_acquire);
            if(accum >= stream->period_frames &&
               stream->bufsize_frames - held >= stream->period_frames &&
               !atomic_exchange_explicit(&stream->cb_pending, TRUE, memory_order_acq_rel))
                wake_next = TRUE;
        }

        params->result = S_OK;
    }

    os_unfair_lock_unlock(&stream->lock);

    if(wake_next)
        semaphore_signal(stream->cb_sem);

    return STATUS_SUCCESS;
}

static NTSTATUS unix_get_capture_buffer(void *args)
{
    struct get_capture_buffer_params *params = args;
    struct coreaudio_stream *stream = handle_get_stream(params->stream);
    UINT32 chunk_bytes, chunk_frames;
    LARGE_INTEGER stamp;
    SIZE_T size;

    os_unfair_lock_lock(&stream->lock);

    if(stream->invalidated){
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        goto end;
    }

    if(stream->getbuf_last){
        params->result = AUDCLNT_E_OUT_OF_ORDER;
        goto end;
    }

    capture_resample(stream);

    *params->frames = 0;

    if(stream->held_frames < stream->period_frames){
        params->result = AUDCLNT_S_BUFFER_EMPTY;
        goto end;
    }

    *params->flags = 0;
    chunk_frames = stream->bufsize_frames - stream->lcl_offs_frames;
    if(chunk_frames < stream->period_frames){
        chunk_bytes = chunk_frames * stream->fmt->nBlockAlign;
        if(!stream->tmp_buffer){
            size = stream->period_frames * stream->fmt->nBlockAlign;
            NtAllocateVirtualMemory(GetCurrentProcess(), (void **)&stream->tmp_buffer, zero_bits,
                                    &size, MEM_COMMIT, PAGE_READWRITE);
        }
        *params->data = stream->tmp_buffer;
        memcpy(*params->data, stream->local_buffer + stream->lcl_offs_frames * stream->fmt->nBlockAlign,
               chunk_bytes);
        memcpy(*params->data + chunk_bytes, stream->local_buffer,
               stream->period_frames * stream->fmt->nBlockAlign - chunk_bytes);
    }else
        *params->data = stream->local_buffer + stream->lcl_offs_frames * stream->fmt->nBlockAlign;

    stream->getbuf_last = *params->frames = stream->period_frames;

    if(params->devpos)
        *params->devpos = stream->written_frames;
    if(params->qpcpos){ /* fixme: qpc of recording time */
        NtQueryPerformanceCounter(&stamp, NULL);
        *params->qpcpos = stamp.QuadPart;
    }
    params->result = S_OK;

end:
    os_unfair_lock_unlock(&stream->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS unix_release_capture_buffer(void *args)
{
    struct release_capture_buffer_params *params = args;
    struct coreaudio_stream *stream = handle_get_stream(params->stream);

    os_unfair_lock_lock(&stream->lock);

    if(stream->invalidated)
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
    else if(!params->done){
        stream->getbuf_last = 0;
        params->result = S_OK;
    }else if(!stream->getbuf_last)
        params->result = AUDCLNT_E_OUT_OF_ORDER;
    else if(stream->getbuf_last != params->done)
        params->result = AUDCLNT_E_INVALID_SIZE;
    else{
        stream->written_frames += params->done;
        stream->held_frames -= params->done;
        stream->lcl_offs_frames += params->done;
        stream->lcl_offs_frames %= stream->bufsize_frames;
        stream->getbuf_last = 0;
        params->result = S_OK;
    }

    os_unfair_lock_unlock(&stream->lock);

    return STATUS_SUCCESS;
}

static NTSTATUS unix_get_next_packet_size(void *args)
{
    struct get_next_packet_size_params *params = args;
    struct coreaudio_stream *stream = handle_get_stream(params->stream);

    os_unfair_lock_lock(&stream->lock);

    if(stream->invalidated){
        os_unfair_lock_unlock(&stream->lock);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }

    capture_resample(stream);

    if(stream->held_frames >= stream->period_frames)
        *params->frames = stream->period_frames;
    else
        *params->frames = 0;

    os_unfair_lock_unlock(&stream->lock);

    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS unix_get_position(void *args)
{
    struct get_position_params *params = args;
    struct coreaudio_stream *stream = handle_get_stream(params->stream);
    LARGE_INTEGER stamp;

    os_unfair_lock_lock(&stream->lock);

    if(stream->invalidated){
        os_unfair_lock_unlock(&stream->lock);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }

    *params->pos = (stream->flow == eRender)
        ? atomic_load_explicit(&stream->render_read_frames, memory_order_acquire)
        : (stream->written_frames - stream->held_frames);

    /* IAudioClock2::GetDevicePosition (params->device == TRUE) reports raw
     * hardware frames; IAudioClock::GetPosition scales by nBlockAlign in
     * shared mode to match unix_get_frequency(). */
    if(!params->device && stream->share == AUDCLNT_SHAREMODE_SHARED)
        *params->pos *= stream->fmt->nBlockAlign;

    if(params->qpctime){
        NtQueryPerformanceCounter(&stamp, NULL);
        *params->qpctime = stamp.QuadPart;
    }

    os_unfair_lock_unlock(&stream->lock);

    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS unix_get_frequency(void *args)
{
    struct get_frequency_params *params = args;
    struct coreaudio_stream *stream = handle_get_stream(params->stream);

    os_unfair_lock_lock(&stream->lock);
    if(stream->share == AUDCLNT_SHAREMODE_SHARED)
        *params->freq = (UINT64)stream->fmt->nSamplesPerSec * stream->fmt->nBlockAlign;
    else
        *params->freq = stream->fmt->nSamplesPerSec;
    os_unfair_lock_unlock(&stream->lock);

    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS unix_is_started(void *args)
{
    struct is_started_params *params = args;
    struct coreaudio_stream *stream = handle_get_stream(params->stream);
    BOOL playing;

    os_unfair_lock_lock(&stream->lock);
    playing = stream->playing;
    os_unfair_lock_unlock(&stream->lock);

    params->result = playing ? S_OK : S_FALSE;
    return STATUS_SUCCESS;
}

static BOOL device_has_scope_channels(AudioDeviceID dev_id, AudioObjectPropertyScope scope)
{
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyStreamConfiguration,
        scope,
        kAudioObjectPropertyElementMain,
    };
    UInt32 size = 0, i;
    AudioBufferList *buffers;
    BOOL has_channels = FALSE;

    if(AudioObjectGetPropertyDataSize(dev_id, &addr, 0, NULL, &size) != noErr || !size)
        return FALSE;
    buffers = malloc(size);
    if(!buffers) return FALSE;
    if(AudioObjectGetPropertyData(dev_id, &addr, 0, NULL, &size, buffers) == noErr){
        for(i = 0; i < buffers->mNumberBuffers; ++i){
            if(buffers->mBuffers[i].mNumberChannels > 0){
                has_channels = TRUE;
                break;
            }
        }
    }
    free(buffers);
    return has_channels;
}

static EndpointFormFactor get_device_form_factor(AudioDeviceID dev_id, EDataFlow flow)
{
    AudioObjectPropertyAddress addr;
    UInt32 data_source = 0, transport = 0, size;

    addr.mSelector = kAudioDevicePropertyDataSource;
    addr.mScope = get_scope(flow);
    addr.mElement = kAudioObjectPropertyElementMain;
    size = sizeof(data_source);
    if(AudioObjectGetPropertyData(dev_id, &addr, 0, NULL, &size, &data_source) == noErr){
        switch(data_source){
        case 0x6864706e: /* 'hdpn' */
            return Headphones;
        case 0x6973706b: /* 'ispk' */
        case 0x6573706b: /* 'espk' */
            return Speakers;
        case 0x6c696e65: /* 'line' */
            return LineLevel;
        case 0x73706466: /* 'spdf' */
            return SPDIF;
        case 0x696d6963: /* 'imic' */
        case 0x656d6963: /* 'emic' */
            return Microphone;
        }
    }

    addr.mSelector = kAudioDevicePropertyTransportType;
    addr.mScope = kAudioObjectPropertyScopeGlobal;
    addr.mElement = kAudioObjectPropertyElementMain;
    size = sizeof(transport);
    if(AudioObjectGetPropertyData(dev_id, &addr, 0, NULL, &size, &transport) == noErr){
        switch(transport){
        case kAudioDeviceTransportTypeHDMI:
        case kAudioDeviceTransportTypeDisplayPort:
            return DigitalAudioDisplayDevice;
        case kAudioDeviceTransportTypeBluetooth:
        case kAudioDeviceTransportTypeBluetoothLE:
            if(device_has_scope_channels(dev_id, kAudioDevicePropertyScopeInput) &&
               device_has_scope_channels(dev_id, kAudioDevicePropertyScopeOutput))
                return Headset;
            return flow == eCapture ? Headset : Headphones;
        case kAudioDeviceTransportTypeAirPlay:
            return Speakers;
        }
    }

    return flow == eCapture ? Microphone : Speakers;
}

static NTSTATUS unix_get_prop_value(void *args)
{
    static constexpr GUID PKEY_AudioEndpoint_GUID = {
        0x1da5d803, 0xd492, 0x4edd, {0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e}
    };
    struct get_prop_value_params *params = args;
    AudioDeviceID dev_id;

    dev_id = dev_id_from_device(params->device);
    if(dev_id == kAudioObjectUnknown){
        params->result = E_FAIL;
        return STATUS_SUCCESS;
    }

    if(IsEqualGUID(&params->prop->fmtid, &PKEY_AudioEndpoint_GUID)){
        switch(params->prop->pid){
        case 0: /* PKEY_AudioEndpoint_FormFactor */
            params->value->vt = VT_UI4;
            params->value->ulVal = get_device_form_factor(dev_id, params->flow);
            params->result = S_OK;
            return STATUS_SUCCESS;
        case 3: /* PKEY_AudioEndpoint_PhysicalSpeakers */
        {
            WAVEFORMATEXTENSIBLE fmt = {};
            if(SUCCEEDED(get_device_channel_layout(dev_id, params->flow, &fmt)) && fmt.dwChannelMask){
                params->value->vt = VT_UI4;
                params->value->ulVal = fmt.dwChannelMask;
                params->result = S_OK;
            }else{
                params->result = E_FAIL;
            }
            return STATUS_SUCCESS;
        }
        }
    }

    params->result = E_NOTIMPL;
    return STATUS_SUCCESS;
}

static NTSTATUS unix_set_volumes(void *args)
{
    struct set_volumes_params *params = args;
    struct coreaudio_stream *stream = handle_get_stream(params->stream);
    BOOL use_hw_vol = FALSE, hw_ok = FALSE;
    float hw_gain = 1.0f;

    /* Apply WASAPI master/session/channel volumes per stream without ever
     * mutating macOS system hardware volume (kAudioDevicePropertyVolumeScalar).
     * When all channels share a uniform 0..1 gain on a render AudioUnit, use
     * CoreAudio's native per-AudioUnit kHALOutputParam_Volume parameter (zero
     * RT callback overhead); otherwise reset kHALOutputParam_Volume to 1.0 and
     * apply per-channel gains in ca_render_cb (vDSP_vsmul for float32).
     * Hold unit_lock across the read-modify-AudioUnitSetParameter sequence
     * (strict lock order: unit_lock -> lock) so concurrent SetVolumes calls
     * cannot reorder hardware vs software gain state. */
    pthread_mutex_lock(&stream->unit_lock);
    os_unfair_lock_lock(&stream->lock);
    if (stream->channel_volumes && stream->fmt)
    {
        UINT32 nch = stream->fmt->nChannels;
        float stack_gains[32];
        float *tmp_gains = nch <= ARRAY_SIZE(stack_gains) ? stack_gains : malloc(nch * sizeof(float));
        bool unity = true, muted = false;
        if (tmp_gains)
        {
            ca_compute_channel_gains(nch, params->master_volume,
                    params->session_volumes, params->volumes,
                    tmp_gains, &unity, &muted);
            for (UINT32 ch = 0; ch < nch; ++ch)
                atomic_store_explicit(&stream->channel_volumes[ch], tmp_gains[ch], memory_order_relaxed);
            atomic_store_explicit(&stream->volume_unity, unity, memory_order_release);
            atomic_store_explicit(&stream->volume_muted, muted, memory_order_release);
            if (stream->flow == eRender &&
                ca_gains_uniform(nch, tmp_gains, &hw_gain) &&
                hw_gain <= 1.0f)
            {
                use_hw_vol = TRUE;
            }
            else
            {
                hw_gain = 1.0f;
                atomic_store_explicit(&stream->hw_volume_active, FALSE, memory_order_release);
            }
            if (tmp_gains != stack_gains)
                free(tmp_gains);
        }
    }
    os_unfair_lock_unlock(&stream->lock);

    if (stream->flow == eRender)
    {
        if (stream->unit &&
            AudioUnitSetParameter(stream->unit, kHALOutputParam_Volume,
                kAudioUnitScope_Global, 0, hw_gain, 0) == noErr && use_hw_vol)
            hw_ok = TRUE;

        os_unfair_lock_lock(&stream->lock);
        stream->hw_volume_active = hw_ok;
        os_unfair_lock_unlock(&stream->lock);
    }
    pthread_mutex_unlock(&stream->unit_lock);

    return STATUS_SUCCESS;
}

static NTSTATUS unix_set_event_handle(void *args)
{
    struct set_event_handle_params *params = args;
    struct coreaudio_stream *stream = handle_get_stream(params->stream);
    HRESULT hr = S_OK;

    os_unfair_lock_lock(&stream->lock);
    if(!stream->unit)
        hr = AUDCLNT_E_DEVICE_INVALIDATED;
    else if(!(stream->flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK))
        hr = AUDCLNT_E_EVENTHANDLE_NOT_EXPECTED;
    else if(stream->event)
        hr = HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
    else
        stream->event = params->event;
    os_unfair_lock_unlock(&stream->lock);

    params->result = hr;
    return STATUS_SUCCESS;
}

static NTSTATUS unix_set_sample_rate(void *args)
{
    struct set_sample_rate_params *params = args;
    struct coreaudio_stream *stream = handle_get_stream(params->stream);
    AudioStreamBasicDescription old_desc, new_desc;
    BOOL was_started;
    OSStatus sc;

    if(!(params->rate > 0.0f) || params->rate > 768'000.0f){
        params->result = E_INVALIDARG;
        return STATUS_SUCCESS;
    }

    pthread_mutex_lock(&stream->unit_lock);
    os_unfair_lock_lock(&stream->lock);
    if(stream->invalidated){
        os_unfair_lock_unlock(&stream->lock);
        pthread_mutex_unlock(&stream->unit_lock);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }
    if(stream->flow != eRender || !stream->unit){
        os_unfair_lock_unlock(&stream->lock);
        pthread_mutex_unlock(&stream->unit_lock);
        params->result = E_NOTIMPL;
        return STATUS_SUCCESS;
    }
    old_desc = stream->dev_desc;
    new_desc = old_desc;
    new_desc.mSampleRate = (Float64)params->rate;
    was_started = stream->unit_started;
    os_unfair_lock_unlock(&stream->lock);

    if(was_started) AudioOutputUnitStop(stream->unit);
    AudioUnitUninitialize(stream->unit);
    sc = AudioUnitSetProperty(stream->unit, kAudioUnitProperty_StreamFormat,
            kAudioUnitScope_Input, 0, &new_desc, sizeof(new_desc));
    if(sc == noErr)
        sc = AudioUnitInitialize(stream->unit);
    if(sc != noErr){
        AudioUnitUninitialize(stream->unit);
        AudioUnitSetProperty(stream->unit, kAudioUnitProperty_StreamFormat,
                kAudioUnitScope_Input, 0, &old_desc, sizeof(old_desc));
        if(AudioUnitInitialize(stream->unit) == noErr && was_started){
            if(AudioOutputUnitStart(stream->unit) != noErr){
                os_unfair_lock_lock(&stream->lock);
                stream->unit_started = FALSE;
                os_unfair_lock_unlock(&stream->lock);
            }
        }else if(was_started){
            os_unfair_lock_lock(&stream->lock);
            stream->unit_started = FALSE;
            os_unfair_lock_unlock(&stream->lock);
        }
        pthread_mutex_unlock(&stream->unit_lock);
        params->result = osstatus_to_hresult(sc);
        return STATUS_SUCCESS;
    }
    if(was_started && AudioOutputUnitStart(stream->unit) != noErr){
        os_unfair_lock_lock(&stream->lock);
        stream->unit_started = FALSE;
        os_unfair_lock_unlock(&stream->lock);
    }

    os_unfair_lock_lock(&stream->lock);
    stream->dev_desc.mSampleRate = new_desc.mSampleRate;
    stream->fmt->nSamplesPerSec = (DWORD)(params->rate + 0.5f);
    {
        DWORD avg_bps = 0;
        stream->fmt->nAvgBytesPerSec = ckd_mul(&avg_bps, stream->fmt->nSamplesPerSec,
                (DWORD)stream->fmt->nBlockAlign) ? ~0u : avg_bps;
    }
    stream->period_frames = muldiv(stream->period, stream->fmt->nSamplesPerSec, 10'000'000);
    os_unfair_lock_unlock(&stream->lock);
    pthread_mutex_unlock(&stream->unit_lock);

    params->result = S_OK;
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    unix_process_attach,
    unix_not_implemented,
    unix_main_loop,
    unix_get_endpoint_ids,
    unix_create_stream,
    unix_release_stream,
    unix_start,
    unix_stop,
    unix_reset,
    unix_timer_loop,
    unix_get_render_buffer,
    unix_release_render_buffer,
    unix_get_capture_buffer,
    unix_release_capture_buffer,
    unix_is_format_supported,
    unix_not_implemented,
    unix_get_mix_format,
    unix_get_device_period,
    unix_get_buffer_size,
    unix_get_latency,
    unix_get_current_padding,
    unix_get_next_packet_size,
    unix_get_frequency,
    unix_get_position,
    unix_set_volumes,
    unix_set_event_handle,
    unix_set_sample_rate,
    unix_not_implemented,
    unix_is_started,
    unix_get_prop_value,
    unix_not_implemented,
    unix_midi_init,
    unix_midi_release,
    unix_midi_out_message,
    unix_midi_in_message,
    unix_midi_notify_wait,
    unix_not_implemented,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_funcs) == funcs_count);

#ifdef _WIN64

typedef UINT PTR32;

static NTSTATUS unix_wow64_main_loop(void *args)
{
    struct
    {
        PTR32 event;
    } *params32 = args;
    struct main_loop_params params =
    {
        .event = ULongToHandle(params32->event)
    };
    return unix_main_loop(&params);
}

static NTSTATUS unix_wow64_get_endpoint_ids(void *args)
{
    struct
    {
        EDataFlow flow;
        PTR32 endpoints;
        unsigned int size;
        HRESULT result;
        unsigned int num;
        unsigned int default_idx;
    } *params32 = args;
    struct get_endpoint_ids_params params =
    {
        .flow = params32->flow,
        .endpoints = ULongToPtr(params32->endpoints),
        .size = params32->size
    };
    unix_get_endpoint_ids(&params);
    params32->size = params.size;
    params32->result = params.result;
    params32->num = params.num;
    params32->default_idx = params.default_idx;
    return STATUS_SUCCESS;
}

static NTSTATUS unix_wow64_create_stream(void *args)
{
    struct
    {
        PTR32 name;
        PTR32 device;
        EDataFlow flow;
        AUDCLNT_SHAREMODE share;
        DWORD flags;
        REFERENCE_TIME duration;
        REFERENCE_TIME period;
        PTR32 fmt;
        HRESULT result;
        PTR32 channel_count;
        PTR32 stream;
    } *params32 = args;
    struct create_stream_params params =
    {
        .name = ULongToPtr(params32->name),
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .share = params32->share,
        .flags = params32->flags,
        .duration = params32->duration,
        .period = params32->period,
        .fmt = ULongToPtr(params32->fmt),
        .channel_count = ULongToPtr(params32->channel_count),
        .stream = ULongToPtr(params32->stream)
    };
    unix_create_stream(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS unix_wow64_release_stream(void *args)
{
    struct
    {
        stream_handle stream;
        PTR32 timer_thread;
        HRESULT result;
    } *params32 = args;
    struct release_stream_params params =
    {
        .stream = params32->stream,
        .timer_thread = ULongToHandle(params32->timer_thread)
    };
    unix_release_stream(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS unix_wow64_get_render_buffer(void *args)
{
    struct
    {
        stream_handle stream;
        UINT32 frames;
        HRESULT result;
        PTR32 data;
    } *params32 = args;
    BYTE *data = NULL;
    struct get_render_buffer_params params =
    {
        .stream = params32->stream,
        .frames = params32->frames,
        .data = &data
    };
    unix_get_render_buffer(&params);
    params32->result = params.result;
    *(unsigned int *)ULongToPtr(params32->data) = PtrToUlong(data);
    return STATUS_SUCCESS;
}

static NTSTATUS unix_wow64_get_capture_buffer(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 data;
        PTR32 frames;
        PTR32 flags;
        PTR32 devpos;
        PTR32 qpcpos;
    } *params32 = args;
    BYTE *data = NULL;
    struct get_capture_buffer_params params =
    {
        .stream = params32->stream,
        .data = &data,
        .frames = ULongToPtr(params32->frames),
        .flags = ULongToPtr(params32->flags),
        .devpos = ULongToPtr(params32->devpos),
        .qpcpos = ULongToPtr(params32->qpcpos)
    };
    unix_get_capture_buffer(&params);
    params32->result = params.result;
    *(unsigned int *)ULongToPtr(params32->data) = PtrToUlong(data);
    return STATUS_SUCCESS;
};

static NTSTATUS unix_wow64_is_format_supported(void *args)
{
    struct
    {
        PTR32 device;
        EDataFlow flow;
        AUDCLNT_SHAREMODE share;
        PTR32 fmt_in;
        HRESULT result;
    } *params32 = args;
    struct is_format_supported_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .share = params32->share,
        .fmt_in = ULongToPtr(params32->fmt_in),
    };
    unix_is_format_supported(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS unix_wow64_get_mix_format(void *args)
{
    struct
    {
        PTR32 device;
        EDataFlow flow;
        PTR32 fmt;
        HRESULT result;
    } *params32 = args;
    struct get_mix_format_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .fmt = ULongToPtr(params32->fmt)
    };
    unix_get_mix_format(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS unix_wow64_get_device_period(void *args)
{
    struct
    {
        PTR32 device;
        EDataFlow flow;
        HRESULT result;
        PTR32 def_period;
        PTR32 min_period;
    } *params32 = args;
    struct get_device_period_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .def_period = ULongToPtr(params32->def_period),
        .min_period = ULongToPtr(params32->min_period),
    };
    unix_get_device_period(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS unix_wow64_get_buffer_size(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 frames;
    } *params32 = args;
    struct get_buffer_size_params params =
    {
        .stream = params32->stream,
        .frames = ULongToPtr(params32->frames)
    };
    unix_get_buffer_size(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS unix_wow64_get_latency(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 latency;
    } *params32 = args;
    struct get_latency_params params =
    {
        .stream = params32->stream,
        .latency = ULongToPtr(params32->latency)
    };
    unix_get_latency(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS unix_wow64_get_current_padding(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 padding;
    } *params32 = args;
    struct get_current_padding_params params =
    {
        .stream = params32->stream,
        .padding = ULongToPtr(params32->padding)
    };
    unix_get_current_padding(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS unix_wow64_get_next_packet_size(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 frames;
    } *params32 = args;
    struct get_next_packet_size_params params =
    {
        .stream = params32->stream,
        .frames = ULongToPtr(params32->frames)
    };
    unix_get_next_packet_size(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS unix_wow64_get_position(void *args)
{
    struct
    {
        stream_handle stream;
        BOOL device;
        HRESULT result;
        PTR32 pos;
        PTR32 qpctime;
    } *params32 = args;
    struct get_position_params params =
    {
        .stream = params32->stream,
        .device = params32->device,
        .pos = ULongToPtr(params32->pos),
        .qpctime = ULongToPtr(params32->qpctime)
    };
    unix_get_position(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS unix_wow64_get_frequency(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 freq;
    } *params32 = args;
    struct get_frequency_params params =
    {
        .stream = params32->stream,
        .freq = ULongToPtr(params32->freq)
    };
    unix_get_frequency(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS unix_wow64_set_volumes(void *args)
{
    struct
    {
        stream_handle stream;
        float master_volume;
        PTR32 volumes;
        PTR32 session_volumes;
    } *params32 = args;
    struct set_volumes_params params =
    {
        .stream = params32->stream,
        .master_volume = params32->master_volume,
        .volumes = ULongToPtr(params32->volumes),
        .session_volumes = ULongToPtr(params32->session_volumes),
    };
    return unix_set_volumes(&params);
}

static NTSTATUS unix_wow64_set_event_handle(void *args)
{
    struct
    {
        stream_handle stream;
        PTR32 event;
        HRESULT result;
    } *params32 = args;
    struct set_event_handle_params params =
    {
        .stream = params32->stream,
        .event = ULongToHandle(params32->event)
    };
    unix_set_event_handle(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS unix_wow64_get_prop_value(void *args)
{
    struct propvariant32
    {
        WORD vt;
        WORD pad1, pad2, pad3;
        union
        {
            ULONG ulVal;
            PTR32 ptr;
            ULARGE_INTEGER uhVal;
        };
    } *value32;
    struct
    {
        PTR32 device;
        EDataFlow flow;
        PTR32 guid;
        PTR32 prop;
        HRESULT result;
        PTR32 value;
        PTR32 buffer; /* caller allocated buffer to hold value's strings */
        PTR32 buffer_size;
    } *params32 = args;
    PROPVARIANT value;
    struct get_prop_value_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .guid = ULongToPtr(params32->guid),
        .prop = ULongToPtr(params32->prop),
        .value = &value,
        .buffer = ULongToPtr(params32->buffer),
        .buffer_size = ULongToPtr(params32->buffer_size)
    };
    unix_get_prop_value(&params);
    params32->result = params.result;
    if (SUCCEEDED(params.result))
    {
        value32 = UlongToPtr(params32->value);
        value32->vt = value.vt;
        switch (value.vt)
        {
        case VT_UI4:
            value32->ulVal = value.ulVal;
            break;
        case VT_LPWSTR:
            value32->ptr = params32->buffer;
            break;
        default:
            FIXME("Unhandled vt %04x\n", value.vt);
        }
    }
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    unix_process_attach,
    unix_not_implemented,
    unix_wow64_main_loop,
    unix_wow64_get_endpoint_ids,
    unix_wow64_create_stream,
    unix_wow64_release_stream,
    unix_start,
    unix_stop,
    unix_reset,
    unix_timer_loop,
    unix_wow64_get_render_buffer,
    unix_release_render_buffer,
    unix_wow64_get_capture_buffer,
    unix_release_capture_buffer,
    unix_wow64_is_format_supported,
    unix_not_implemented,
    unix_wow64_get_mix_format,
    unix_wow64_get_device_period,
    unix_wow64_get_buffer_size,
    unix_wow64_get_latency,
    unix_wow64_get_current_padding,
    unix_wow64_get_next_packet_size,
    unix_wow64_get_frequency,
    unix_wow64_get_position,
    unix_wow64_set_volumes,
    unix_wow64_set_event_handle,
    unix_set_sample_rate,
    unix_not_implemented,
    unix_is_started,
    unix_wow64_get_prop_value,
    unix_not_implemented,
    unix_wow64_midi_init,
    unix_midi_release,
    unix_wow64_midi_out_message,
    unix_wow64_midi_in_message,
    unix_wow64_midi_notify_wait,
    unix_not_implemented,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_wow64_funcs) == funcs_count);

#endif /* _WIN64 */
