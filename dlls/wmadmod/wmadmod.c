/*
 * WMA Decoder DMO / MF Transform
 *
 * Copyright 2022-2024 Rémi Bernon for CodeWeavers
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
#include "audio_decoder.h"

#include "dmoreg.h"
#include "dmort.h"
#include "dshow.h"
#include "mediaerr.h"
#include "rpcproxy.h"

#include "wine/debug.h"
#include "wine/winedmo_com.h"

WINE_DEFAULT_DEBUG_CHANNEL(dmo);

static const GUID MFAudioFormat_XMAudio2 = {0x00000166, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

static const GUID *const wma_decoder_input_types[] =
{
    &MEDIASUBTYPE_MSAUDIO1,
    &MFAudioFormat_WMAudioV8,
    &MFAudioFormat_WMAudioV9,
    &MFAudioFormat_WMAudio_Lossless,
    &MFAudioFormat_XMAudio2,
};

static const GUID *const wma_decoder_output_types[] =
{
    &MFAudioFormat_Float,
    &MFAudioFormat_PCM,
};

struct wma_decoder
{
    struct audio_decoder base;
    IMediaObject IMediaObject_iface;
    IPropertyBag IPropertyBag_iface;

    DMO_MEDIA_TYPE dmo_input_type;
    DMO_MEDIA_TYPE dmo_output_type;
};

static inline struct wma_decoder *impl_from_base(struct audio_decoder *base)
{
    return CONTAINING_RECORD(base, struct wma_decoder, base);
}

static inline struct wma_decoder *impl_from_IMediaObject(IMediaObject *iface)
{
    return CONTAINING_RECORD(iface, struct wma_decoder, IMediaObject_iface);
}

WINEDMO_DEFINE_PROPERTY_BAG_STUB(wma_decoder, IPropertyBag_iface, base.outer);

static HRESULT wma_query_interface(struct audio_decoder *base, REFIID iid, void **out)
{
    struct wma_decoder *wma = impl_from_base(base);

    if (IsEqualGUID(iid, &IID_IMediaObject))
        *out = &wma->IMediaObject_iface;
    else if (IsEqualIID(iid, &IID_IPropertyBag))
        *out = &wma->IPropertyBag_iface;
    else
        return E_NOINTERFACE;

    IUnknown_AddRef((IUnknown *)*out);
    return S_OK;
}

static HRESULT wma_sync_mf_to_dmo(IMFMediaType *src, DMO_MEDIA_TYPE *dmo_dst, IMFMediaType **mf_dst)
{
    HRESULT hr;

    MoFreeMediaType(dmo_dst);
    memset(dmo_dst, 0, sizeof(*dmo_dst));
    if (!src)
        return S_OK;

    if (FAILED(hr = MFInitAMMediaTypeFromMFMediaType(src, GUID_NULL, (AM_MEDIA_TYPE *)dmo_dst)))
        return hr;

    if (FAILED(hr = MFCreateMediaTypeFromRepresentation(AM_MEDIA_TYPE_REPRESENTATION, dmo_dst, mf_dst)))
    {
        MoFreeMediaType(dmo_dst);
        memset(dmo_dst, 0, sizeof(*dmo_dst));
        return hr;
    }

    return S_OK;
}

static HRESULT wma_on_set_input_type(struct audio_decoder *base, IMFMediaType *type)
{
    struct wma_decoder *wma = impl_from_base(base);
    return wma_sync_mf_to_dmo(type, &wma->dmo_input_type, &base->input_type);
}

static HRESULT wma_on_set_output_type(struct audio_decoder *base, IMFMediaType *type)
{
    struct wma_decoder *wma = impl_from_base(base);
    return wma_sync_mf_to_dmo(type, &wma->dmo_output_type, &base->output_type);
}

static void wma_cleanup(struct audio_decoder *base)
{
    struct wma_decoder *wma = impl_from_base(base);
    MoFreeMediaType(&wma->dmo_input_type);
    MoFreeMediaType(&wma->dmo_output_type);
}

static HRESULT WINAPI media_object_QueryInterface(IMediaObject *iface, REFIID iid, void **obj)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    return IUnknown_QueryInterface(decoder->base.outer, iid, obj);
}

static ULONG WINAPI media_object_AddRef(IMediaObject *iface)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    return IUnknown_AddRef(decoder->base.outer);
}

static ULONG WINAPI media_object_Release(IMediaObject *iface)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    return IUnknown_Release(decoder->base.outer);
}

static HRESULT WINAPI media_object_GetStreamCount(IMediaObject *iface, DWORD *input, DWORD *output)
{
    TRACE("iface %p, input %p, output %p.\n", iface, input, output);
    *input = *output = 1;
    return S_OK;
}

static HRESULT WINAPI media_object_GetInputStreamInfo(IMediaObject *iface, DWORD index, DWORD *flags)
{
    TRACE("iface %p, index %lu, flags %p.\n", iface, index, flags);
    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;
    if (!flags)
        return E_POINTER;
    *flags = 0x1 | 0x2; /* DMO_INPUT_STREAMF_WHOLE_SAMPLES | DMO_INPUT_STREAMF_SINGLE_SAMPLE_PER_BUFFER */
    return S_OK;
}

static HRESULT WINAPI media_object_GetOutputStreamInfo(IMediaObject *iface, DWORD index, DWORD *flags)
{
    TRACE("iface %p, index %lu, flags %p.\n", iface, index, flags);
    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;
    if (!flags)
        return E_POINTER;
    *flags = DMO_OUTPUT_STREAMF_WHOLE_SAMPLES;
    return S_OK;
}

static HRESULT WINAPI media_object_GetInputType(IMediaObject *iface, DWORD index, DWORD type_index,
        DMO_MEDIA_TYPE *type)
{
    TRACE("iface %p, index %lu, type_index %lu, type %p.\n", iface, index, type_index, type);

    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;
    if (type_index >= ARRAY_SIZE(wma_decoder_input_types))
        return DMO_E_NO_MORE_ITEMS;
    if (!type)
        return S_OK;

    memset(type, 0, sizeof(*type));
    type->majortype = MFMediaType_Audio;
    type->subtype = *wma_decoder_input_types[type_index];
    type->bFixedSizeSamples = FALSE;
    type->bTemporalCompression = TRUE;
    type->lSampleSize = 0;

    return S_OK;
}

static HRESULT media_object_GetOutputType_locked(struct wma_decoder *decoder, DWORD index, DWORD type_index,
        DMO_MEDIA_TYPE *type)
{
    UINT32 depth = 16, channels, rate;
    IMFMediaType *media_type;
    HRESULT hr;

    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;
    if (type_index >= 1)
        return DMO_E_NO_MORE_ITEMS;
    if (IsEqualGUID(&decoder->dmo_input_type.majortype, &GUID_NULL))
        return DMO_E_TYPE_NOT_SET;
    if (!type)
        return S_OK;

    if (FAILED(hr = MFCreateMediaTypeFromRepresentation(AM_MEDIA_TYPE_REPRESENTATION,
            &decoder->dmo_input_type, &media_type)))
        return hr;

    if (SUCCEEDED(IMFMediaType_GetUINT32(media_type, &MF_MT_AUDIO_BITS_PER_SAMPLE, &depth))
            && depth == 32)
        hr = IMFMediaType_SetGUID(media_type, &MF_MT_SUBTYPE, &MFAudioFormat_Float);
    else
    {
        depth = 16;
        hr = IMFMediaType_SetGUID(media_type, &MF_MT_SUBTYPE, &MFAudioFormat_PCM);
        if (SUCCEEDED(hr))
            hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_BITS_PER_SAMPLE, depth);
    }

    if (SUCCEEDED(hr))
        hr = IMFMediaType_GetUINT32(media_type, &MF_MT_AUDIO_NUM_CHANNELS, &channels);
    if (SUCCEEDED(hr))
        hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_BLOCK_ALIGNMENT, depth * channels / 8);

    if (SUCCEEDED(hr))
        hr = IMFMediaType_GetUINT32(media_type, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
    if (SUCCEEDED(hr))
        hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, depth * channels / 8 * rate);

    if (SUCCEEDED(hr))
        hr = IMFMediaType_DeleteItem(media_type, &MF_MT_USER_DATA);
    if (SUCCEEDED(hr))
        hr = MFInitAMMediaTypeFromMFMediaType(media_type, GUID_NULL, (AM_MEDIA_TYPE *)type);

    IMFMediaType_Release(media_type);
    return hr;
}

static HRESULT WINAPI media_object_GetOutputType(IMediaObject *iface, DWORD index, DWORD type_index,
        DMO_MEDIA_TYPE *type)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, type_index %lu, type %p.\n", iface, index, type_index, type);

    EnterCriticalSection(&decoder->base.cs);
    hr = media_object_GetOutputType_locked(decoder, index, type_index, type);
    LeaveCriticalSection(&decoder->base.cs);
    return hr;
}

static HRESULT media_object_SetInputType_locked(struct wma_decoder *decoder, DWORD index,
        const DMO_MEDIA_TYPE *type, DWORD flags)
{
    unsigned int i;

    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;

    if (flags & DMO_SET_TYPEF_CLEAR)
    {
        if (flags != DMO_SET_TYPEF_CLEAR)
            return E_INVALIDARG;
        MoFreeMediaType(&decoder->dmo_input_type);
        memset(&decoder->dmo_input_type, 0, sizeof(decoder->dmo_input_type));
        if (decoder->base.input_type)
        {
            IMFMediaType_Release(decoder->base.input_type);
            decoder->base.input_type = NULL;
        }
        decoder->base.input_buf_size = 0;
        winedmo_audio_decoder_destroy(&decoder->base.decoder);
        return S_OK;
    }
    if (!type)
        return E_POINTER;
    if (flags & ~DMO_SET_TYPEF_TEST_ONLY)
        return E_INVALIDARG;

    if (!IsEqualGUID(&type->majortype, &MEDIATYPE_Audio))
        return DMO_E_TYPE_NOT_ACCEPTED;

    for (i = 0; i < ARRAY_SIZE(wma_decoder_input_types); ++i)
        if (IsEqualGUID(&type->subtype, wma_decoder_input_types[i]))
            break;
    if (i == ARRAY_SIZE(wma_decoder_input_types))
        return DMO_E_TYPE_NOT_ACCEPTED;

    if (flags & DMO_SET_TYPEF_TEST_ONLY)
        return S_OK;

    MoFreeMediaType(&decoder->dmo_input_type);
    memset(&decoder->dmo_input_type, 0, sizeof(decoder->dmo_input_type));
    if (FAILED(MoCopyMediaType(&decoder->dmo_input_type, type)))
        return E_OUTOFMEMORY;

    if (decoder->base.input_type)
    {
        IMFMediaType_Release(decoder->base.input_type);
        decoder->base.input_type = NULL;
    }
    MFCreateMediaTypeFromRepresentation(AM_MEDIA_TYPE_REPRESENTATION,
            &decoder->dmo_input_type, &decoder->base.input_type);
    decoder->base.input_buf_size = (decoder->dmo_input_type.pbFormat
            && decoder->dmo_input_type.cbFormat >= sizeof(WAVEFORMATEX))
            ? ((const WAVEFORMATEX *)decoder->dmo_input_type.pbFormat)->nBlockAlign : 0;

    winedmo_audio_decoder_destroy(&decoder->base.decoder);
    return S_OK;
}

static HRESULT WINAPI media_object_SetInputType(IMediaObject *iface, DWORD index,
        const DMO_MEDIA_TYPE *type, DWORD flags)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, type %p, flags %#lx.\n", iface, index, type, flags);

    EnterCriticalSection(&decoder->base.cs);
    hr = media_object_SetInputType_locked(decoder, index, type, flags);
    LeaveCriticalSection(&decoder->base.cs);
    return hr;
}

static HRESULT media_object_SetOutputType_locked(struct wma_decoder *decoder, DWORD index,
        const DMO_MEDIA_TYPE *type, DWORD flags)
{
    struct winedmo_decoder new_decoder = {0};
    const WAVEFORMATEX *out_wfx;
    unsigned int i;
    HRESULT hr;

    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;

    if (flags & DMO_SET_TYPEF_CLEAR)
    {
        if (flags != DMO_SET_TYPEF_CLEAR)
            return E_INVALIDARG;
        MoFreeMediaType(&decoder->dmo_output_type);
        memset(&decoder->dmo_output_type, 0, sizeof(decoder->dmo_output_type));
        if (decoder->base.output_type)
        {
            IMFMediaType_Release(decoder->base.output_type);
            decoder->base.output_type = NULL;
        }
        decoder->base.output_buf_size = 0;
        winedmo_audio_decoder_destroy(&decoder->base.decoder);
        return S_OK;
    }
    if (!type)
        return E_POINTER;
    if (flags & ~DMO_SET_TYPEF_TEST_ONLY)
        return E_INVALIDARG;

    if (!IsEqualGUID(&type->majortype, &MEDIATYPE_Audio))
        return DMO_E_TYPE_NOT_ACCEPTED;

    for (i = 0; i < ARRAY_SIZE(wma_decoder_output_types); ++i)
        if (IsEqualGUID(&type->subtype, wma_decoder_output_types[i]))
            break;
    if (i == ARRAY_SIZE(wma_decoder_output_types))
        return DMO_E_TYPE_NOT_ACCEPTED;

    if (IsEqualGUID(&decoder->dmo_input_type.majortype, &GUID_NULL))
        return DMO_E_TYPE_NOT_SET;

    if (!IsEqualGUID(&type->formattype, &FORMAT_WaveFormatEx))
        return DMO_E_TYPE_NOT_ACCEPTED;

    if (!decoder->dmo_input_type.pbFormat || !type->pbFormat ||
        ((WAVEFORMATEX *)decoder->dmo_input_type.pbFormat)->nChannels !=
            ((WAVEFORMATEX *)type->pbFormat)->nChannels)
        return DMO_E_TYPE_NOT_ACCEPTED;

    if (FAILED(hr = audio_decoder_create_from_wfx(&decoder->dmo_input_type.subtype,
            (const WAVEFORMATEX *)decoder->dmo_input_type.pbFormat, decoder->dmo_input_type.cbFormat,
            &type->subtype, (const WAVEFORMATEX *)type->pbFormat, type->cbFormat, &new_decoder)))
        return DMO_E_TYPE_NOT_ACCEPTED;

    if (flags & DMO_SET_TYPEF_TEST_ONLY)
    {
        winedmo_audio_decoder_destroy(&new_decoder);
        return S_OK;
    }

    MoFreeMediaType(&decoder->dmo_output_type);
    memset(&decoder->dmo_output_type, 0, sizeof(decoder->dmo_output_type));
    if (FAILED(hr = MoCopyMediaType(&decoder->dmo_output_type, type)))
    {
        winedmo_audio_decoder_destroy(&new_decoder);
        return hr;
    }

    if (decoder->base.output_type)
    {
        IMFMediaType_Release(decoder->base.output_type);
        decoder->base.output_type = NULL;
    }
    MFCreateMediaTypeFromRepresentation(AM_MEDIA_TYPE_REPRESENTATION,
            &decoder->dmo_output_type, &decoder->base.output_type);
    out_wfx = (const WAVEFORMATEX *)decoder->dmo_output_type.pbFormat;
    decoder->base.output_buf_size = 1024 * out_wfx->nBlockAlign * out_wfx->nChannels;
    if (decoder->base.output_buf_size < 0x10000)
        decoder->base.output_buf_size = 0x10000;

    winedmo_audio_decoder_destroy(&decoder->base.decoder);
    decoder->base.decoder = new_decoder;

    return S_OK;
}

static HRESULT WINAPI media_object_SetOutputType(IMediaObject *iface, DWORD index,
        const DMO_MEDIA_TYPE *type, DWORD flags)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, type %p, flags %#lx.\n", iface, index, type, flags);

    EnterCriticalSection(&decoder->base.cs);
    hr = media_object_SetOutputType_locked(decoder, index, type, flags);
    LeaveCriticalSection(&decoder->base.cs);
    return hr;
}

static HRESULT media_object_GetInputCurrentType_locked(struct wma_decoder *decoder, DWORD index, DMO_MEDIA_TYPE *type)
{
    if (index)
        return DMO_E_INVALIDSTREAMINDEX;
    if (IsEqualGUID(&decoder->dmo_input_type.majortype, &GUID_NULL))
        return DMO_E_TYPE_NOT_SET;
    if (!type)
        return E_POINTER;
    return MoCopyMediaType(type, &decoder->dmo_input_type);
}

static HRESULT WINAPI media_object_GetInputCurrentType(IMediaObject *iface, DWORD index, DMO_MEDIA_TYPE *type)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, type %p.\n", iface, index, type);

    EnterCriticalSection(&decoder->base.cs);
    hr = media_object_GetInputCurrentType_locked(decoder, index, type);
    LeaveCriticalSection(&decoder->base.cs);
    return hr;
}

static HRESULT media_object_GetOutputCurrentType_locked(struct wma_decoder *decoder, DWORD index, DMO_MEDIA_TYPE *type)
{
    if (index)
        return DMO_E_INVALIDSTREAMINDEX;
    if (IsEqualGUID(&decoder->dmo_output_type.majortype, &GUID_NULL))
        return DMO_E_TYPE_NOT_SET;
    if (!type)
        return E_POINTER;
    return MoCopyMediaType(type, &decoder->dmo_output_type);
}

static HRESULT WINAPI media_object_GetOutputCurrentType(IMediaObject *iface, DWORD index, DMO_MEDIA_TYPE *type)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, type %p.\n", iface, index, type);

    EnterCriticalSection(&decoder->base.cs);
    hr = media_object_GetOutputCurrentType_locked(decoder, index, type);
    LeaveCriticalSection(&decoder->base.cs);
    return hr;
}

static HRESULT media_object_GetInputSizeInfo_locked(struct wma_decoder *decoder, DWORD index, DWORD *size,
        DWORD *lookahead, DWORD *alignment)
{
    if (!size || !lookahead || !alignment)
        return E_POINTER;
    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;
    if (IsEqualGUID(&decoder->dmo_input_type.majortype, &GUID_NULL))
        return DMO_E_TYPE_NOT_SET;

    *size = decoder->dmo_input_type.pbFormat ? ((WAVEFORMATEX *)decoder->dmo_input_type.pbFormat)->nBlockAlign : 0;
    *lookahead = 0;
    *alignment = 1;
    return S_OK;
}

static HRESULT WINAPI media_object_GetInputSizeInfo(IMediaObject *iface, DWORD index, DWORD *size,
        DWORD *lookahead, DWORD *alignment)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, size %p, lookahead %p, alignment %p.\n", iface, index, size,
            lookahead, alignment);

    EnterCriticalSection(&decoder->base.cs);
    hr = media_object_GetInputSizeInfo_locked(decoder, index, size, lookahead, alignment);
    LeaveCriticalSection(&decoder->base.cs);
    return hr;
}

static HRESULT media_object_GetOutputSizeInfo_locked(struct wma_decoder *decoder, DWORD index, DWORD *size,
        DWORD *alignment)
{
    if (!size || !alignment)
        return E_POINTER;
    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;
    if (IsEqualGUID(&decoder->dmo_output_type.majortype, &GUID_NULL))
        return DMO_E_TYPE_NOT_SET;

    *size = 8192;
    *alignment = 1;

    return S_OK;
}

static HRESULT WINAPI media_object_GetOutputSizeInfo(IMediaObject *iface, DWORD index, DWORD *size, DWORD *alignment)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, size %p, alignment %p.\n", iface, index, size, alignment);

    EnterCriticalSection(&decoder->base.cs);
    hr = media_object_GetOutputSizeInfo_locked(decoder, index, size, alignment);
    LeaveCriticalSection(&decoder->base.cs);
    return hr;
}

static HRESULT WINAPI media_object_GetInputMaxLatency(IMediaObject *iface, DWORD index, REFERENCE_TIME *latency)
{
    FIXME("iface %p, index %lu, latency %p stub!\n", iface, index, latency);
    return E_NOTIMPL;
}

static HRESULT WINAPI media_object_SetInputMaxLatency(IMediaObject *iface, DWORD index, REFERENCE_TIME latency)
{
    FIXME("iface %p, index %lu, latency %s stub!\n", iface, index, wine_dbgstr_longlong(latency));
    return E_NOTIMPL;
}

static HRESULT WINAPI media_object_Flush(IMediaObject *iface)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p.\n", iface);

    EnterCriticalSection(&decoder->base.cs);
    if (!decoder->base.decoder.handle)
        hr = DMO_E_TYPE_NOT_SET;
    else
        hr = winedmo_audio_decoder_flush(decoder->base.decoder) ? E_FAIL : S_OK;
    LeaveCriticalSection(&decoder->base.cs);
    return hr;
}

static HRESULT WINAPI media_object_Discontinuity(IMediaObject *iface, DWORD index)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr = S_OK;

    TRACE("iface %p, index %lu.\n", iface, index);

    EnterCriticalSection(&decoder->base.cs);
    if (index > 0)
        hr = DMO_E_INVALIDSTREAMINDEX;
    else if (decoder->base.decoder.handle)
        winedmo_audio_decoder_drain(decoder->base.decoder);
    LeaveCriticalSection(&decoder->base.cs);
    return hr;
}

static HRESULT WINAPI media_object_AllocateStreamingResources(IMediaObject *iface)
{
    TRACE("iface %p.\n", iface);
    return S_OK;
}

static HRESULT WINAPI media_object_FreeStreamingResources(IMediaObject *iface)
{
    TRACE("iface %p.\n", iface);
    return S_OK;
}

static HRESULT WINAPI media_object_GetInputStatus(IMediaObject *iface, DWORD index, DWORD *flags)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, flags %p.\n", iface, index, flags);

    EnterCriticalSection(&decoder->base.cs);
    if (index > 0)
        hr = DMO_E_INVALIDSTREAMINDEX;
    else if (!flags)
        hr = E_POINTER;
    else if (!decoder->base.decoder.handle)
        hr = DMO_E_TYPE_NOT_SET;
    else
    {
        *flags = DMO_INPUT_STATUSF_ACCEPT_DATA;
        hr = S_OK;
    }
    LeaveCriticalSection(&decoder->base.cs);
    return hr;
}

static HRESULT media_object_ProcessInput_locked(struct wma_decoder *decoder, DWORD index,
        IMediaBuffer *buffer, DWORD flags, REFERENCE_TIME timestamp, REFERENCE_TIME timelength)
{
    struct winedmo_decoder_packet pkt = {0};
    BYTE *data = NULL;
    DWORD len = 0;
    NTSTATUS status;
    HRESULT hr;

    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;
    if (!decoder->base.decoder.handle)
        return DMO_E_TYPE_NOT_SET;
    if (!buffer)
        return E_POINTER;

    if (FAILED(hr = IMediaBuffer_GetBufferAndLength(buffer, &data, &len)))
        return hr;

    pkt.data = data;
    pkt.size = len;
    if (flags & DMO_INPUT_DATA_BUFFERF_TIME)
    {
        pkt.flags |= WINEDMO_DECODER_PKT_FLAG_HAS_PTS;
        pkt.pts = timestamp;
    }
    if (flags & DMO_INPUT_DATA_BUFFERF_TIMELENGTH)
        pkt.duration = timelength;

    status = winedmo_audio_decoder_process_input(decoder->base.decoder, &pkt);
    return status ? E_FAIL : S_OK;
}

static HRESULT WINAPI media_object_ProcessInput(IMediaObject *iface, DWORD index,
        IMediaBuffer *buffer, DWORD flags, REFERENCE_TIME timestamp, REFERENCE_TIME timelength)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, buffer %p, flags %#lx, timestamp %s, timelength %s.\n", iface,
             index, buffer, flags, wine_dbgstr_longlong(timestamp), wine_dbgstr_longlong(timelength));

    EnterCriticalSection(&decoder->base.cs);
    hr = media_object_ProcessInput_locked(decoder, index, buffer, flags, timestamp, timelength);
    LeaveCriticalSection(&decoder->base.cs);
    return hr;
}

static HRESULT media_object_ProcessOutput_locked(struct wma_decoder *decoder, DWORD flags, DWORD count,
        DMO_OUTPUT_DATA_BUFFER *buffers, DWORD *status)
{
    struct winedmo_decoder_output_info info = {0};
    BYTE *data = NULL;
    DWORD cur_len = 0, max_len = 0;
    NTSTATUS ntstatus;
    HRESULT hr;

    if (!decoder->base.decoder.handle)
        return DMO_E_TYPE_NOT_SET;
    if (count != 1 || !buffers)
        return E_INVALIDARG;

    if (status)
        *status = 0;
    buffers[0].dwStatus = 0;

    if (!buffers[0].pBuffer)
    {
        if (flags & DMO_PROCESS_OUTPUT_DISCARD_WHEN_NO_BUFFER)
        {
            ntstatus = winedmo_audio_decoder_process_output(decoder->base.decoder, NULL, 0, &info);
            if (ntstatus == STATUS_NO_MORE_ENTRIES)
                return S_FALSE;
            if (ntstatus)
                return E_FAIL;
            if (info.remaining)
                buffers[0].dwStatus |= DMO_OUTPUT_DATA_BUFFERF_INCOMPLETE;
            return S_OK;
        }
        return E_POINTER;
    }

    if (FAILED(hr = IMediaBuffer_GetBufferAndLength(buffers[0].pBuffer, &data, &cur_len)) ||
        FAILED(hr = IMediaBuffer_GetMaxLength(buffers[0].pBuffer, &max_len)))
        return hr;

    ntstatus = winedmo_audio_decoder_process_output(decoder->base.decoder, data, max_len, &info);
    if (ntstatus == STATUS_NO_MORE_ENTRIES)
    {
        IMediaBuffer_SetLength(buffers[0].pBuffer, 0);
        return S_FALSE;
    }
    if (ntstatus == STATUS_BUFFER_TOO_SMALL)
    {
        IMediaBuffer_SetLength(buffers[0].pBuffer, 0);
        return E_INVALIDARG;
    }
    if (ntstatus)
    {
        IMediaBuffer_SetLength(buffers[0].pBuffer, 0);
        return E_FAIL;
    }

    if (FAILED(hr = IMediaBuffer_SetLength(buffers[0].pBuffer, info.size)))
        return hr;

    buffers[0].dwStatus = DMO_OUTPUT_DATA_BUFFERF_SYNCPOINT | DMO_OUTPUT_DATA_BUFFERF_TIMELENGTH;
    buffers[0].rtTimelength = info.duration;
    if (info.flags & WINEDMO_DECODER_OUT_FLAG_HAS_PTS)
    {
        buffers[0].dwStatus |= DMO_OUTPUT_DATA_BUFFERF_TIME;
        buffers[0].rtTimestamp = info.pts;
    }
    if (info.remaining)
        buffers[0].dwStatus |= DMO_OUTPUT_DATA_BUFFERF_INCOMPLETE;

    return S_OK;
}

static HRESULT WINAPI media_object_ProcessOutput(IMediaObject *iface, DWORD flags, DWORD count,
        DMO_OUTPUT_DATA_BUFFER *buffers, DWORD *status)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, flags %#lx, count %lu, buffers %p, status %p.\n", iface, flags, count, buffers, status);

    EnterCriticalSection(&decoder->base.cs);
    hr = media_object_ProcessOutput_locked(decoder, flags, count, buffers, status);
    LeaveCriticalSection(&decoder->base.cs);
    return hr;
}

static HRESULT WINAPI media_object_Lock(IMediaObject *iface, LONG lock)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);

    TRACE("iface %p, lock %ld.\n", iface, lock);

    if (lock)
        EnterCriticalSection(&decoder->base.cs);
    else
        LeaveCriticalSection(&decoder->base.cs);
    return S_OK;
}

static const IMediaObjectVtbl media_object_vtbl =
{
    media_object_QueryInterface,
    media_object_AddRef,
    media_object_Release,
    media_object_GetStreamCount,
    media_object_GetInputStreamInfo,
    media_object_GetOutputStreamInfo,
    media_object_GetInputType,
    media_object_GetOutputType,
    media_object_SetInputType,
    media_object_SetOutputType,
    media_object_GetInputCurrentType,
    media_object_GetOutputCurrentType,
    media_object_GetInputSizeInfo,
    media_object_GetOutputSizeInfo,
    media_object_GetInputMaxLatency,
    media_object_SetInputMaxLatency,
    media_object_Flush,
    media_object_Discontinuity,
    media_object_AllocateStreamingResources,
    media_object_FreeStreamingResources,
    media_object_GetInputStatus,
    media_object_ProcessInput,
    media_object_ProcessOutput,
    media_object_Lock,
};

static const struct winedmo_audio_mft_desc wma_decoder_desc =
{
    .input_subtypes = wma_decoder_input_types,
    .input_type_count = ARRAY_SIZE(wma_decoder_input_types),
    .aggregatable = TRUE,
    .downmix_stereo = FALSE,
    .fixed_stream_info = FALSE,
    .require_wma_attrs = TRUE,
    .strict_process_message = TRUE,
    .null_output_need_more = TRUE,
    .query_interface = wma_query_interface,
    .on_set_input_type = wma_on_set_input_type,
    .on_set_output_type = wma_on_set_output_type,
    .cleanup = wma_cleanup,
};

static HRESULT WINAPI wma_decoder_factory_CreateInstance(IClassFactory *iface, IUnknown *outer,
        REFIID riid, void **out)
{
    struct wma_decoder *decoder;
    HRESULT hr;

    TRACE("iface %p, outer %p, riid %s, out %p.\n", iface, outer, debugstr_guid(riid), out);

    if (outer && !IsEqualGUID(riid, &IID_IUnknown))
        return E_NOINTERFACE;

    *out = NULL;
    if (!(decoder = calloc(1, sizeof(*decoder))))
        return E_OUTOFMEMORY;

    audio_decoder_init(&decoder->base, &wma_decoder_desc, outer);
    decoder->IMediaObject_iface.lpVtbl = &media_object_vtbl;
    decoder->IPropertyBag_iface.lpVtbl = &property_bag_vtbl;

    hr = IUnknown_QueryInterface(&decoder->base.IUnknown_inner, riid, out);
    IUnknown_Release(&decoder->base.IUnknown_inner);
    return hr;
}

WINEDMO_DEFINE_CLASS_FACTORY_BASE()
WINEDMO_DEFINE_CLASS_FACTORY(wma_decoder_factory, wma_decoder_factory_CreateInstance);

/***********************************************************************
 *              DllGetClassObject (wmadmod.@)
 */
HRESULT WINAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void **out)
{
    if (IsEqualGUID(clsid, &CLSID_WMADecMediaObject))
        return IClassFactory_QueryInterface(&wma_decoder_factory, riid, out);

    *out = NULL;
    FIXME("Unknown clsid %s.\n", debugstr_guid(clsid));
    return CLASS_E_CLASSNOTAVAILABLE;
}

/***********************************************************************
 *              DllRegisterServer (wmadmod.@)
 */
HRESULT WINAPI DllRegisterServer(void)
{
    MFT_REGISTER_TYPE_INFO wma_decoder_mft_inputs[] =
    {
        {MFMediaType_Audio, MEDIASUBTYPE_MSAUDIO1},
        {MFMediaType_Audio, MFAudioFormat_WMAudioV8},
        {MFMediaType_Audio, MFAudioFormat_WMAudioV9},
        {MFMediaType_Audio, MFAudioFormat_WMAudio_Lossless},
    };
    MFT_REGISTER_TYPE_INFO wma_decoder_mft_outputs[] =
    {
        {MFMediaType_Audio, MFAudioFormat_PCM},
        {MFMediaType_Audio, MFAudioFormat_Float},
    };
    DMO_PARTIAL_MEDIATYPE wma_decoder_dmo_outputs[] =
    {
        {.type = MEDIATYPE_Audio, .subtype = MEDIASUBTYPE_PCM},
        {.type = MEDIATYPE_Audio, .subtype = MEDIASUBTYPE_IEEE_FLOAT},
    };
    DMO_PARTIAL_MEDIATYPE wma_decoder_dmo_inputs[] =
    {
        {.type = MEDIATYPE_Audio, .subtype = MEDIASUBTYPE_MSAUDIO1},
        {.type = MEDIATYPE_Audio, .subtype = MEDIASUBTYPE_WMAUDIO2},
        {.type = MEDIATYPE_Audio, .subtype = MEDIASUBTYPE_WMAUDIO3},
        {.type = MEDIATYPE_Audio, .subtype = MEDIASUBTYPE_WMAUDIO_LOSSLESS},
    };
    HRESULT hr;

    TRACE("\n");

    if (FAILED(hr = __wine_register_resources()))
        return hr;
    if (FAILED(hr = MFTRegister(CLSID_WMADecMediaObject, MFT_CATEGORY_AUDIO_DECODER,
            (WCHAR *)L"WMAudio Decoder MFT", MFT_ENUM_FLAG_SYNCMFT,
            ARRAY_SIZE(wma_decoder_mft_inputs), wma_decoder_mft_inputs,
            ARRAY_SIZE(wma_decoder_mft_outputs), wma_decoder_mft_outputs, NULL)))
        return hr;
    if (FAILED(hr = DMORegister(L"WMAudio Decoder DMO", &CLSID_WMADecMediaObject, &DMOCATEGORY_AUDIO_DECODER, 0,
            ARRAY_SIZE(wma_decoder_dmo_inputs), wma_decoder_dmo_inputs,
            ARRAY_SIZE(wma_decoder_dmo_outputs), wma_decoder_dmo_outputs)))
        return hr;

    return S_OK;
}

/***********************************************************************
 *              DllUnregisterServer (wmadmod.@)
 */
HRESULT WINAPI DllUnregisterServer(void)
{
    HRESULT hr;

    TRACE("\n");

    if (FAILED(hr = __wine_unregister_resources()))
        return hr;
    if (FAILED(hr = MFTUnregister(CLSID_WMADecMediaObject)))
        return hr;
    if (FAILED(hr = DMOUnregister(&CLSID_WMADecMediaObject, &DMOCATEGORY_AUDIO_DECODER)))
        return hr;

    return S_OK;
}
