/*
 * DirectShow MPEG Layer-3 Decoder Filter (l3codecx.ax)
 *
 * Copyright 2024 Rémi Bernon for CodeWeavers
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

#include "ntstatus.h"
#define WIN32_NO_STATUS

#include <stdarg.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>

#define COBJMACROS
#include "windef.h"
#include "winbase.h"

#include "dshow.h"
#include "mmreg.h"
#include "mpegtype.h"
#include "rpcproxy.h"

#include "wine/debug.h"
#include "wine/strmbase.h"
#include "wine/winedmo.h"

WINE_DEFAULT_DEBUG_CHANNEL(quartz);

#include "initguid.h"

DEFINE_GUID(CLSID_MPEGLayer3Decoder,0x38be3000,0xdbf4,0x11d0,0x86,0x0e,0x00,0xa0,0x24,0xcf,0xef,0x6d);
DEFINE_GUID(MEDIASUBTYPE_MP3,WAVE_FORMAT_MPEGLAYER3,0x0000,0x0010,0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71);

struct mp3_decoder
{
    struct strmbase_filter filter;
    struct strmbase_sink sink;
    struct strmbase_source source;
    struct strmbase_passthrough passthrough;

    struct winedmo_decoder decoder;
    bool discontinuity;
};

static inline struct mp3_decoder *impl_from_strmbase_filter(struct strmbase_filter *iface)
{
    return CONTAINING_RECORD(iface, struct mp3_decoder, filter);
}

static struct strmbase_pin *mp3_decoder_get_pin(struct strmbase_filter *iface, unsigned int index)
{
    struct mp3_decoder *filter = impl_from_strmbase_filter(iface);
    if (index == 0)
        return &filter->sink.pin;
    if (index == 1)
        return &filter->source.pin;
    return NULL;
}

static void mp3_decoder_destroy(struct strmbase_filter *iface)
{
    struct mp3_decoder *filter = impl_from_strmbase_filter(iface);

    winedmo_audio_decoder_destroy(&filter->decoder);
    strmbase_passthrough_cleanup(&filter->passthrough);
    strmbase_source_cleanup(&filter->source);
    strmbase_sink_cleanup(&filter->sink);
    strmbase_filter_cleanup(&filter->filter);
    free(filter);
}

static HRESULT mp3_decoder_init_stream(struct strmbase_filter *iface)
{
    struct mp3_decoder *filter = impl_from_strmbase_filter(iface);
    struct winedmo_audio_decoder_config cfg = {0};
    const WAVEFORMATEX *in_fmt, *out_fmt;
    NTSTATUS status;
    HRESULT hr;

    if (!filter->source.pin.peer)
        return S_OK;

    in_fmt = (const WAVEFORMATEX *)filter->sink.pin.mt.pbFormat;
    out_fmt = (const WAVEFORMATEX *)filter->source.pin.mt.pbFormat;

    cfg.subtype = MFAudioFormat_MP3;
    cfg.channels = in_fmt->nChannels;
    cfg.sample_rate = in_fmt->nSamplesPerSec;
    cfg.bits_per_sample = in_fmt->wBitsPerSample;
    cfg.block_align = in_fmt->nBlockAlign;
    cfg.avg_bytes_per_sec = in_fmt->nAvgBytesPerSec;

    cfg.output.format_tag = WAVE_FORMAT_PCM;
    cfg.output.channels = out_fmt->nChannels;
    cfg.output.sample_rate = out_fmt->nSamplesPerSec;
    cfg.output.bits_per_sample = out_fmt->wBitsPerSample ? out_fmt->wBitsPerSample : 16;

    if ((status = winedmo_audio_decoder_create(&cfg, NULL, 0, &filter->decoder)))
    {
        ERR("winedmo_audio_decoder_create failed, status %#lx.\n", status);
        return E_FAIL;
    }

    filter->discontinuity = true;

    if (FAILED(hr = IMemAllocator_Commit(filter->source.pAllocator)))
        ERR("Failed to commit allocator, hr %#lx.\n", hr);

    return S_OK;
}

static HRESULT mp3_decoder_cleanup_stream(struct strmbase_filter *iface)
{
    struct mp3_decoder *filter = impl_from_strmbase_filter(iface);

    if (filter->source.pin.peer)
    {
        IMemAllocator_Decommit(filter->source.pAllocator);

        EnterCriticalSection(&filter->filter.stream_cs);
        winedmo_audio_decoder_destroy(&filter->decoder);
        LeaveCriticalSection(&filter->filter.stream_cs);
    }

    return S_OK;
}

static const struct strmbase_filter_ops filter_ops =
{
    .filter_get_pin = mp3_decoder_get_pin,
    .filter_destroy = mp3_decoder_destroy,
    .filter_init_stream = mp3_decoder_init_stream,
    .filter_cleanup_stream = mp3_decoder_cleanup_stream,
};

static HRESULT mp3_decoder_deliver_output(struct mp3_decoder *filter)
{
    const WAVEFORMATEX *out_fmt = (const WAVEFORMATEX *)filter->source.pin.mt.pbFormat;
    struct winedmo_decoder_output_info info;
    IMediaSample *output_sample;
    BYTE *dst_ptr;
    LONG dst_cap;
    NTSTATUS status;
    HRESULT hr;

    for (;;)
    {
        if (FAILED(hr = IMemAllocator_GetBuffer(filter->source.pAllocator, &output_sample, NULL, NULL, 0)))
            return hr;

        if (FAILED(hr = IMediaSample_GetPointer(output_sample, &dst_ptr)))
        {
            IMediaSample_Release(output_sample);
            return hr;
        }
        dst_cap = IMediaSample_GetSize(output_sample);

        memset(&info, 0, sizeof(info));
        status = winedmo_audio_decoder_process_output(filter->decoder, dst_ptr, dst_cap, &info);
        if (status == STATUS_NO_MORE_ENTRIES)
        {
            IMediaSample_Release(output_sample);
            return S_OK;
        }
        if (status != STATUS_SUCCESS)
        {
            ERR("winedmo_audio_decoder_process_output failed, status %#lx.\n", status);
            IMediaSample_Release(output_sample);
            return E_FAIL;
        }

        IMediaSample_SetActualDataLength(output_sample, info.size);
        IMediaSample_SetSyncPoint(output_sample, TRUE);
        IMediaSample_SetPreroll(output_sample, FALSE);
        IMediaSample_SetDiscontinuity(output_sample, filter->discontinuity);
        filter->discontinuity = false;

        if (info.flags & WINEDMO_DECODER_OUT_FLAG_HAS_PTS)
        {
            REFERENCE_TIME start = info.pts;
            REFERENCE_TIME dur = info.duration;
            REFERENCE_TIME end;
            if (!dur && out_fmt->nAvgBytesPerSec)
                dur = MulDiv(info.size, 10000000, out_fmt->nAvgBytesPerSec);
            end = start + dur;
            IMediaSample_SetTime(output_sample, &start, &end);
        }
        else
        {
            IMediaSample_SetTime(output_sample, NULL, NULL);
        }

        hr = IMemInputPin_Receive(filter->source.pMemInputPin, output_sample);
        IMediaSample_Release(output_sample);
        if (FAILED(hr) || hr == S_FALSE)
            return hr;
    }
}

static HRESULT mp3_decoder_sink_query_accept(struct strmbase_pin *pin, const AM_MEDIA_TYPE *mt)
{
    const WAVEFORMATEX *format;

    if (!IsEqualGUID(&mt->majortype, &MEDIATYPE_Audio)
            || !IsEqualGUID(&mt->formattype, &FORMAT_WaveFormatEx)
            || mt->cbFormat < sizeof(WAVEFORMATEX))
        return S_FALSE;

    format = (const WAVEFORMATEX *)mt->pbFormat;
    if (format->wFormatTag != WAVE_FORMAT_MPEGLAYER3)
        return S_FALSE;

    return S_OK;
}

static HRESULT mp3_decoder_sink_query_interface(struct strmbase_pin *pin, REFIID iid, void **out)
{
    struct mp3_decoder *filter = impl_from_strmbase_filter(pin->filter);

    if (IsEqualGUID(iid, &IID_IMemInputPin))
        *out = &filter->sink.IMemInputPin_iface;
    else
        return E_NOINTERFACE;

    IUnknown_AddRef((IUnknown *)*out);
    return S_OK;
}

static HRESULT WINAPI mp3_decoder_sink_receive(struct strmbase_sink *pin, IMediaSample *sample)
{
    struct mp3_decoder *filter = impl_from_strmbase_filter(pin->pin.filter);
    struct winedmo_decoder_packet pkt = {0};
    REFERENCE_TIME start = 0, end = 0;
    BYTE *src_ptr;
    LONG src_len;
    NTSTATUS status;
    HRESULT hr;

    if (!filter->source.pMemInputPin)
    {
        WARN("Source is not connected, returning VFW_E_NOT_CONNECTED.\n");
        return VFW_E_NOT_CONNECTED;
    }

    if (filter->filter.state == State_Stopped)
        return VFW_E_WRONG_STATE;

    if (filter->sink.flushing)
        return S_FALSE;

    if (!filter->decoder.handle)
        return VFW_E_WRONG_STATE;

    if (FAILED(hr = IMediaSample_GetPointer(sample, &src_ptr)))
        return hr;
    src_len = IMediaSample_GetActualDataLength(sample);
    if (src_len <= 0)
        return S_OK;

    pkt.data = src_ptr;
    pkt.size = (UINT32)src_len;
    if (IMediaSample_GetTime(sample, &start, &end) == S_OK)
    {
        pkt.flags |= WINEDMO_DECODER_PKT_FLAG_HAS_PTS;
        pkt.pts = start;
        pkt.duration = end > start ? (end - start) : 0;
    }
    if (IMediaSample_IsDiscontinuity(sample) == S_OK)
    {
        pkt.flags |= WINEDMO_DECODER_PKT_FLAG_DISCONTINUITY;
        filter->discontinuity = true;
    }

    status = winedmo_audio_decoder_process_input(filter->decoder, &pkt);
    if (status == STATUS_DEVICE_BUSY)
    {
        if (FAILED(hr = mp3_decoder_deliver_output(filter)))
            return hr;
        status = winedmo_audio_decoder_process_input(filter->decoder, &pkt);
    }
    if (status != STATUS_SUCCESS)
    {
        ERR("winedmo_audio_decoder_process_input failed, status %#lx.\n", status);
        return E_FAIL;
    }

    return mp3_decoder_deliver_output(filter);
}

static HRESULT mp3_decoder_sink_eos(struct strmbase_sink *pin)
{
    struct mp3_decoder *filter = impl_from_strmbase_filter(pin->pin.filter);

    if (filter->decoder.handle && filter->source.pMemInputPin)
    {
        winedmo_audio_decoder_drain(filter->decoder);
        mp3_decoder_deliver_output(filter);
    }

    if (filter->source.pin.peer)
        return IPin_EndOfStream(filter->source.pin.peer);
    return S_OK;
}

static HRESULT mp3_decoder_sink_begin_flush(struct strmbase_sink *pin)
{
    struct mp3_decoder *filter = impl_from_strmbase_filter(pin->pin.filter);

    if (filter->source.pin.peer)
        return IPin_BeginFlush(filter->source.pin.peer);
    return S_OK;
}

static HRESULT mp3_decoder_sink_end_flush(struct strmbase_sink *pin)
{
    struct mp3_decoder *filter = impl_from_strmbase_filter(pin->pin.filter);

    EnterCriticalSection(&filter->filter.stream_cs);
    if (filter->decoder.handle)
        winedmo_audio_decoder_flush(filter->decoder);
    filter->discontinuity = true;
    LeaveCriticalSection(&filter->filter.stream_cs);

    if (filter->source.pin.peer)
        return IPin_EndFlush(filter->source.pin.peer);
    return S_OK;
}

static HRESULT mp3_decoder_sink_new_segment(struct strmbase_sink *pin,
        REFERENCE_TIME start, REFERENCE_TIME stop, double rate)
{
    struct mp3_decoder *filter = impl_from_strmbase_filter(pin->pin.filter);

    if (filter->source.pin.peer)
        return IPin_NewSegment(filter->source.pin.peer, start, stop, rate);
    return S_OK;
}

static const struct strmbase_sink_ops sink_ops =
{
    .base.pin_query_accept = mp3_decoder_sink_query_accept,
    .base.pin_query_interface = mp3_decoder_sink_query_interface,
    .pfnReceive = mp3_decoder_sink_receive,
    .sink_eos = mp3_decoder_sink_eos,
    .sink_begin_flush = mp3_decoder_sink_begin_flush,
    .sink_end_flush = mp3_decoder_sink_end_flush,
    .sink_new_segment = mp3_decoder_sink_new_segment,
};

static HRESULT mp3_decoder_source_query_accept(struct strmbase_pin *pin, const AM_MEDIA_TYPE *mt)
{
    struct mp3_decoder *filter = impl_from_strmbase_filter(pin->filter);

    if (!filter->sink.pin.peer)
        return S_FALSE;

    if (!IsEqualGUID(&mt->majortype, &MEDIATYPE_Audio)
            || !IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_PCM))
        return S_FALSE;

    return S_OK;
}

static HRESULT mp3_decoder_source_get_media_type(struct strmbase_pin *pin, unsigned int index, AM_MEDIA_TYPE *mt)
{
    struct mp3_decoder *filter = impl_from_strmbase_filter(pin->filter);
    const WAVEFORMATEX *input_format;
    WAVEFORMATEX *output_format;

    if (!filter->sink.pin.peer || index > 0)
        return VFW_S_NO_MORE_ITEMS;

    input_format = (const WAVEFORMATEX *)filter->sink.pin.mt.pbFormat;

    if (!(output_format = CoTaskMemAlloc(sizeof(*output_format))))
        return E_OUTOFMEMORY;

    memset(output_format, 0, sizeof(*output_format));
    output_format->wFormatTag = WAVE_FORMAT_PCM;
    output_format->nSamplesPerSec = input_format->nSamplesPerSec;
    output_format->nChannels = input_format->nChannels;
    output_format->wBitsPerSample = 16;
    output_format->nBlockAlign = output_format->nChannels * output_format->wBitsPerSample / 8;
    output_format->nAvgBytesPerSec = output_format->nBlockAlign * output_format->nSamplesPerSec;

    memset(mt, 0, sizeof(*mt));
    mt->majortype = MEDIATYPE_Audio;
    mt->subtype = MEDIASUBTYPE_PCM;
    mt->bFixedSizeSamples = TRUE;
    mt->lSampleSize = 1152 * output_format->nBlockAlign;
    mt->formattype = FORMAT_WaveFormatEx;
    mt->cbFormat = sizeof(*output_format);
    mt->pbFormat = (BYTE *)output_format;

    return S_OK;
}

static HRESULT mp3_decoder_source_query_interface(struct strmbase_pin *pin, REFIID iid, void **out)
{
    struct mp3_decoder *filter = impl_from_strmbase_filter(pin->filter);

    if (IsEqualGUID(iid, &IID_IMediaPosition))
        *out = &filter->passthrough.IMediaPosition_iface;
    else if (IsEqualGUID(iid, &IID_IMediaSeeking))
        *out = &filter->passthrough.IMediaSeeking_iface;
    else
        return E_NOINTERFACE;

    IUnknown_AddRef((IUnknown *)*out);
    return S_OK;
}

static HRESULT WINAPI mp3_decoder_source_decide_buffer_size(struct strmbase_source *pin,
        IMemAllocator *allocator, ALLOCATOR_PROPERTIES *props)
{
    struct mp3_decoder *filter = impl_from_strmbase_filter(pin->pin.filter);
    ALLOCATOR_PROPERTIES ret_props;
    LONG sample_size = filter->source.pin.mt.lSampleSize;

    if (sample_size < 4608)
        sample_size = 4608;

    props->cBuffers = max(props->cBuffers, 8);
    props->cbBuffer = max(props->cbBuffer, sample_size * 4);
    props->cbAlign = max(props->cbAlign, 1);

    return IMemAllocator_SetProperties(allocator, props, &ret_props);
}

static const struct strmbase_source_ops source_ops =
{
    .base.pin_query_accept = mp3_decoder_source_query_accept,
    .base.pin_get_media_type = mp3_decoder_source_get_media_type,
    .base.pin_query_interface = mp3_decoder_source_query_interface,
    .pfnAttemptConnection = BaseOutputPinImpl_AttemptConnection,
    .pfnDecideAllocator = BaseOutputPinImpl_DecideAllocator,
    .pfnDecideBufferSize = mp3_decoder_source_decide_buffer_size,
};

static HRESULT mpeg_layer3_decoder_create(IUnknown *outer, IUnknown **out)
{
    struct mp3_decoder *object;

    if (winedmo_audio_decoder_check(&MFAudioFormat_MP3))
    {
        ERR("FFmpeg MP3 audio decoder is not available.\n");
        return E_FAIL;
    }

    if (!(object = calloc(1, sizeof(*object))))
        return E_OUTOFMEMORY;

    strmbase_filter_init(&object->filter, outer, &CLSID_MPEGLayer3Decoder, &filter_ops);
    strmbase_sink_init(&object->sink, &object->filter, L"XForm In", &sink_ops, NULL);
    strmbase_source_init(&object->source, &object->filter, L"XForm Out", &source_ops);

    strmbase_passthrough_init(&object->passthrough, (IUnknown *)&object->source.pin.IPin_iface);
    ISeekingPassThru_Init(&object->passthrough.ISeekingPassThru_iface, FALSE, &object->sink.pin.IPin_iface);

    TRACE("Created MPEG Layer-3 decoder %p.\n", object);
    *out = &object->filter.IUnknown_inner;
    return S_OK;
}

static inline HRESULT WINAPI class_factory_QueryInterface(IClassFactory *iface, REFIID riid, void **out)
{
    *out = IsEqualGUID(riid, &IID_IClassFactory) || IsEqualGUID(riid, &IID_IUnknown) ? iface : NULL;
    return *out ? S_OK : E_NOINTERFACE;
}
static inline ULONG WINAPI class_factory_AddRef(IClassFactory *iface)
{
    return 2;
}
static inline ULONG WINAPI class_factory_Release(IClassFactory *iface)
{
    return 1;
}
static HRESULT WINAPI mpeg_layer3_decoder_factory_CreateInstance(IClassFactory *iface,
        IUnknown *outer, REFIID riid, void **out)
{
    IUnknown *unk;
    HRESULT hr;

    *out = NULL;
    if (outer && !IsEqualGUID(riid, &IID_IUnknown))
        return CLASS_E_NOAGGREGATION;

    if (FAILED(hr = mpeg_layer3_decoder_create(outer, &unk)))
        return hr;

    hr = IUnknown_QueryInterface(unk, riid, out);
    IUnknown_Release(unk);
    return hr;
}
static inline HRESULT WINAPI class_factory_LockServer(IClassFactory *iface, BOOL dolock)
{
    return S_OK;
}

static const IClassFactoryVtbl mpeg_layer3_decoder_factory_vtbl =
{
    class_factory_QueryInterface,
    class_factory_AddRef,
    class_factory_Release,
    mpeg_layer3_decoder_factory_CreateInstance,
    class_factory_LockServer,
};

static IClassFactory mpeg_layer3_decoder_factory = {&mpeg_layer3_decoder_factory_vtbl};

/***********************************************************************
 *              DllGetClassObject (l3codecx.@)
 */
HRESULT WINAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void **out)
{
    if (IsEqualGUID(clsid, &CLSID_MPEGLayer3Decoder))
        return IClassFactory_QueryInterface(&mpeg_layer3_decoder_factory, iid, out);

    *out = NULL;
    FIXME("Unknown clsid %s.\n", debugstr_guid(clsid));
    return CLASS_E_CLASSNOTAVAILABLE;
}

/***********************************************************************
 *              DllRegisterServer (l3codecx.@)
 */
HRESULT WINAPI DllRegisterServer(void)
{
    static const REGPINTYPES mpeg_layer3_decoder_inputs[] =
    {
        {&MEDIATYPE_Audio, &MEDIASUBTYPE_MP3},
    };
    static const REGPINTYPES mpeg_layer3_decoder_outputs[] =
    {
        {&MEDIATYPE_Audio, &MEDIASUBTYPE_PCM},
    };
    static const REGFILTERPINS2 mpeg_layer3_decoder_pins[] =
    {
        {
            .nMediaTypes = ARRAY_SIZE(mpeg_layer3_decoder_inputs),
            .lpMediaType = mpeg_layer3_decoder_inputs,
        },
        {
            .dwFlags = REG_PINFLAG_B_OUTPUT,
            .nMediaTypes = ARRAY_SIZE(mpeg_layer3_decoder_outputs),
            .lpMediaType = mpeg_layer3_decoder_outputs,
        },
    };
    static const REGFILTER2 mpeg_layer3_decoder_desc =
    {
        .dwVersion = 2,
        .dwMerit = 0x00810000,
        .cPins2 = ARRAY_SIZE(mpeg_layer3_decoder_pins),
        .rgPins2 = mpeg_layer3_decoder_pins,
    };

    IFilterMapper2 *mapper;
    HRESULT hr;

    TRACE(".\n");

    if (FAILED(hr = __wine_register_resources()))
        return hr;

    if (FAILED(hr = CoCreateInstance(&CLSID_FilterMapper2, NULL, CLSCTX_INPROC_SERVER,
            &IID_IFilterMapper2, (void **)&mapper)))
        return hr;
    hr = IFilterMapper2_RegisterFilter(mapper, &CLSID_MPEGLayer3Decoder, L"MPEG Layer-3 Decoder", NULL,
            NULL, NULL, &mpeg_layer3_decoder_desc);
    IFilterMapper2_Release(mapper);
    return hr;
}

/***********************************************************************
 *              DllUnregisterServer (l3codecx.@)
 */
HRESULT WINAPI DllUnregisterServer(void)
{
    IFilterMapper2 *mapper;
    HRESULT hr;

    TRACE(".\n");

    if (FAILED(hr = __wine_unregister_resources()))
        return hr;

    if (FAILED(hr = CoCreateInstance(&CLSID_FilterMapper2, NULL, CLSCTX_INPROC_SERVER,
            &IID_IFilterMapper2, (void **)&mapper)))
        return hr;
    hr = IFilterMapper2_UnregisterFilter(mapper, NULL, NULL, &CLSID_MPEGLayer3Decoder);
    IFilterMapper2_Release(mapper);
    return S_OK;
}
