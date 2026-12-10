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

#include <stddef.h>
#include <stdarg.h>
#include <stdlib.h>

#define COBJMACROS
#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"

#include "dmoreg.h"
#include "dmort.h"
#include "dshow.h"
#include "ks.h"
#include "ksmedia.h"
#include "mediaerr.h"
#include "mfapi.h"
#include "mferror.h"
#include "mfidl.h"
#include "mfobjects.h"
#include "mftransform.h"
#include "rpcproxy.h"
#include "wmcodecdsp.h"

#include "wine/debug.h"
#include "wine/winedmo.h"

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
    IUnknown IUnknown_inner;
    IMFTransform IMFTransform_iface;
    IMediaObject IMediaObject_iface;
    IPropertyBag IPropertyBag_iface;
    IUnknown *outer;
    LONG refcount;
    CRITICAL_SECTION cs;

    DMO_MEDIA_TYPE input_type;
    DMO_MEDIA_TYPE output_type;

    DWORD input_buf_size;
    DWORD output_buf_size;

    struct winedmo_decoder decoder;
};

static inline struct wma_decoder *impl_from_IUnknown(IUnknown *iface)
{
    return CONTAINING_RECORD(iface, struct wma_decoder, IUnknown_inner);
}

static HRESULT create_winedmo_decoder(const DMO_MEDIA_TYPE *input_type, const DMO_MEDIA_TYPE *output_type,
        struct winedmo_decoder *out_dec)
{
    struct winedmo_audio_decoder_config cfg = {0};
    const WAVEFORMATEX *in_wfx, *out_wfx;
    const BYTE *extradata = NULL;
    UINT32 extradata_size = 0;
    NTSTATUS status;

    out_dec->handle = 0;

    if (!input_type->pbFormat || input_type->cbFormat < sizeof(WAVEFORMATEX) ||
        !output_type->pbFormat || output_type->cbFormat < sizeof(WAVEFORMATEX))
        return MF_E_INVALIDMEDIATYPE;

    in_wfx = (const WAVEFORMATEX *)input_type->pbFormat;
    out_wfx = (const WAVEFORMATEX *)output_type->pbFormat;

    cfg.subtype = input_type->subtype;
    cfg.channels = in_wfx->nChannels;
    cfg.sample_rate = in_wfx->nSamplesPerSec;
    cfg.bits_per_sample = in_wfx->wBitsPerSample;
    cfg.block_align = in_wfx->nBlockAlign;
    cfg.avg_bytes_per_sec = in_wfx->nAvgBytesPerSec;

    if (in_wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && in_wfx->cbSize >= 22 &&
            input_type->cbFormat >= sizeof(WAVEFORMATEXTENSIBLE))
    {
        cfg.channel_mask = ((const WAVEFORMATEXTENSIBLE *)in_wfx)->dwChannelMask;
    }

    if (in_wfx->cbSize && input_type->cbFormat > sizeof(WAVEFORMATEX))
    {
        UINT32 avail = input_type->cbFormat - sizeof(WAVEFORMATEX);
        extradata = (const BYTE *)(in_wfx + 1);
        extradata_size = in_wfx->cbSize < avail ? in_wfx->cbSize : avail;
    }

    if (IsEqualGUID(&output_type->subtype, &MFAudioFormat_Float))
        cfg.output.format_tag = WAVE_FORMAT_IEEE_FLOAT;
    else if (IsEqualGUID(&output_type->subtype, &MFAudioFormat_PCM))
        cfg.output.format_tag = WAVE_FORMAT_PCM;
    else
        return MF_E_INVALIDMEDIATYPE;

    cfg.output.channels = out_wfx->nChannels;
    cfg.output.sample_rate = out_wfx->nSamplesPerSec;
    cfg.output.bits_per_sample = out_wfx->wBitsPerSample
            ? out_wfx->wBitsPerSample
            : (cfg.output.format_tag == WAVE_FORMAT_IEEE_FLOAT ? 32 : 16);
    if (out_wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && out_wfx->cbSize >= 22 &&
            output_type->cbFormat >= sizeof(WAVEFORMATEXTENSIBLE))
    {
        cfg.output.channel_mask = ((const WAVEFORMATEXTENSIBLE *)out_wfx)->dwChannelMask;
    }

    status = winedmo_audio_decoder_create(&cfg, extradata, extradata_size, out_dec);
    if (status)
    {
        WARN("winedmo_audio_decoder_create failed, status %#lx.\n", status);
        return MF_E_INVALIDMEDIATYPE;
    }

    return S_OK;
}

static HRESULT try_create_decoder(struct wma_decoder *decoder)
{
    winedmo_audio_decoder_destroy(&decoder->decoder);
    return create_winedmo_decoder(&decoder->input_type, &decoder->output_type, &decoder->decoder);
}

static HRESULT WINAPI unknown_QueryInterface(IUnknown *iface, REFIID iid, void **out)
{
    struct wma_decoder *decoder = impl_from_IUnknown(iface);

    TRACE("iface %p, iid %s, out %p.\n", iface, debugstr_guid(iid), out);

    if (IsEqualGUID(iid, &IID_IUnknown))
        *out = &decoder->IUnknown_inner;
    else if (IsEqualGUID(iid, &IID_IMFTransform))
        *out = &decoder->IMFTransform_iface;
    else if (IsEqualGUID(iid, &IID_IMediaObject))
        *out = &decoder->IMediaObject_iface;
    else if (IsEqualIID(iid, &IID_IPropertyBag))
        *out = &decoder->IPropertyBag_iface;
    else
    {
        *out = NULL;
        WARN("%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid(iid));
        return E_NOINTERFACE;
    }

    IUnknown_AddRef((IUnknown *)*out);
    return S_OK;
}

static ULONG WINAPI unknown_AddRef(IUnknown *iface)
{
    struct wma_decoder *decoder = impl_from_IUnknown(iface);
    ULONG refcount = InterlockedIncrement(&decoder->refcount);

    TRACE("iface %p increasing refcount to %lu.\n", decoder, refcount);

    return refcount;
}

static ULONG WINAPI unknown_Release(IUnknown *iface)
{
    struct wma_decoder *decoder = impl_from_IUnknown(iface);
    ULONG refcount = InterlockedDecrement(&decoder->refcount);

    TRACE("iface %p decreasing refcount to %lu.\n", decoder, refcount);

    if (!refcount)
    {
        winedmo_audio_decoder_destroy(&decoder->decoder);
        MoFreeMediaType(&decoder->input_type);
        MoFreeMediaType(&decoder->output_type);
        DeleteCriticalSection(&decoder->cs);
        free(decoder);
    }

    return refcount;
}

static const IUnknownVtbl unknown_vtbl =
{
    unknown_QueryInterface,
    unknown_AddRef,
    unknown_Release,
};

static struct wma_decoder *impl_from_IMFTransform(IMFTransform *iface)
{
    return CONTAINING_RECORD(iface, struct wma_decoder, IMFTransform_iface);
}

static HRESULT WINAPI transform_QueryInterface(IMFTransform *iface, REFIID iid, void **out)
{
    struct wma_decoder *decoder = impl_from_IMFTransform(iface);
    return IUnknown_QueryInterface(decoder->outer, iid, out);
}

static ULONG WINAPI transform_AddRef(IMFTransform *iface)
{
    struct wma_decoder *decoder = impl_from_IMFTransform(iface);
    return IUnknown_AddRef(decoder->outer);
}

static ULONG WINAPI transform_Release(IMFTransform *iface)
{
    struct wma_decoder *decoder = impl_from_IMFTransform(iface);
    return IUnknown_Release(decoder->outer);
}

static HRESULT WINAPI transform_GetStreamLimits(IMFTransform *iface, DWORD *input_minimum,
        DWORD *input_maximum, DWORD *output_minimum, DWORD *output_maximum)
{
    TRACE("iface %p, input_minimum %p, input_maximum %p, output_minimum %p, output_maximum %p.\n",
            iface, input_minimum, input_maximum, output_minimum, output_maximum);
    *input_minimum = *input_maximum = *output_minimum = *output_maximum = 1;
    return S_OK;
}

static HRESULT WINAPI transform_GetStreamCount(IMFTransform *iface, DWORD *inputs, DWORD *outputs)
{
    TRACE("iface %p, inputs %p, outputs %p.\n", iface, inputs, outputs);
    *inputs = *outputs = 1;
    return S_OK;
}

static HRESULT WINAPI transform_GetStreamIDs(IMFTransform *iface, DWORD input_size, DWORD *inputs,
        DWORD output_size, DWORD *outputs)
{
    TRACE("iface %p, input_size %lu, inputs %p, output_size %lu, outputs %p.\n", iface,
            input_size, inputs, output_size, outputs);
    return E_NOTIMPL;
}

static HRESULT transform_GetInputStreamInfo_locked(struct wma_decoder *decoder, DWORD id,
        MFT_INPUT_STREAM_INFO *info)
{
    if (IsEqualGUID(&decoder->input_type.majortype, &GUID_NULL)
            || IsEqualGUID(&decoder->output_type.majortype, &GUID_NULL))
    {
        memset(info, 0, sizeof(*info));
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    }

    info->hnsMaxLatency = 0;
    info->dwFlags = 0;
    info->cbSize = decoder->input_buf_size;
    info->cbMaxLookahead = 0;
    info->cbAlignment = 1;
    return S_OK;
}

static HRESULT WINAPI transform_GetInputStreamInfo(IMFTransform *iface, DWORD id, MFT_INPUT_STREAM_INFO *info)
{
    struct wma_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %lu, info %p.\n", iface, id, info);

    EnterCriticalSection(&decoder->cs);
    hr = transform_GetInputStreamInfo_locked(decoder, id, info);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_GetOutputStreamInfo_locked(struct wma_decoder *decoder, DWORD id,
        MFT_OUTPUT_STREAM_INFO *info)
{
    if (IsEqualGUID(&decoder->input_type.majortype, &GUID_NULL)
            || IsEqualGUID(&decoder->output_type.majortype, &GUID_NULL))
    {
        memset(info, 0, sizeof(*info));
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    }

    info->dwFlags = 0;
    info->cbSize = decoder->output_buf_size;
    info->cbAlignment = 1;
    return S_OK;
}

static HRESULT WINAPI transform_GetOutputStreamInfo(IMFTransform *iface, DWORD id, MFT_OUTPUT_STREAM_INFO *info)
{
    struct wma_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %lu, info %p.\n", iface, id, info);

    EnterCriticalSection(&decoder->cs);
    hr = transform_GetOutputStreamInfo_locked(decoder, id, info);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT WINAPI transform_GetAttributes(IMFTransform *iface, IMFAttributes **attributes)
{
    TRACE("iface %p, attributes %p.\n", iface, attributes);
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_GetInputStreamAttributes(IMFTransform *iface, DWORD id, IMFAttributes **attributes)
{
    TRACE("iface %p, id %#lx, attributes %p.\n", iface, id, attributes);
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_GetOutputStreamAttributes(IMFTransform *iface, DWORD id, IMFAttributes **attributes)
{
    TRACE("iface %p, id %#lx, attributes %p.\n", iface, id, attributes);
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_DeleteInputStream(IMFTransform *iface, DWORD id)
{
    TRACE("iface %p, id %#lx.\n", iface, id);
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_AddInputStreams(IMFTransform *iface, DWORD streams, DWORD *ids)
{
    TRACE("iface %p, streams %lu, ids %p.\n", iface, streams, ids);
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_GetInputAvailableType(IMFTransform *iface, DWORD id, DWORD index,
        IMFMediaType **type)
{
    FIXME("iface %p, id %lu, index %lu, type %p stub!\n", iface, id, index, type);
    return E_NOTIMPL;
}

static HRESULT transform_GetOutputAvailableType_locked(struct wma_decoder *decoder, DWORD id, DWORD index,
        IMFMediaType **type)
{
    UINT32 sample_size, block_alignment;
    IMFMediaType *media_type;
    const GUID *output_type;
    WAVEFORMATEX *wfx;
    HRESULT hr;

    if (IsEqualGUID(&decoder->input_type.majortype, &GUID_NULL))
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    *type = NULL;

    if (index >= ARRAY_SIZE(wma_decoder_output_types))
        return MF_E_NO_MORE_TYPES;
    output_type = wma_decoder_output_types[index];

    if (FAILED(hr = MFCreateMediaType(&media_type)))
        return hr;

    if (FAILED(hr = IMFMediaType_SetGUID(media_type, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio)))
        goto done;
    if (FAILED(hr = IMFMediaType_SetGUID(media_type, &MF_MT_SUBTYPE, output_type)))
        goto done;

    if (IsEqualGUID(output_type, &MFAudioFormat_Float))
        sample_size = 32;
    else if (IsEqualGUID(output_type, &MFAudioFormat_PCM))
        sample_size = 16;
    else
    {
        FIXME("Subtype %s not implemented!\n", debugstr_guid(output_type));
        hr = E_NOTIMPL;
        goto done;
    }

    if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_BITS_PER_SAMPLE, sample_size)))
        goto done;

    wfx = (WAVEFORMATEX *)decoder->input_type.pbFormat;
    if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_NUM_CHANNELS, wfx->nChannels)))
        goto done;
    if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_SAMPLES_PER_SECOND, wfx->nSamplesPerSec)))
        goto done;

    block_alignment = sample_size * wfx->nChannels / 8;
    if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_BLOCK_ALIGNMENT, block_alignment)))
        goto done;
    if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, wfx->nSamplesPerSec * block_alignment)))
        goto done;

    if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_ALL_SAMPLES_INDEPENDENT, 1)))
        goto done;
    if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_FIXED_SIZE_SAMPLES, 1)))
        goto done;
    if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_PREFER_WAVEFORMATEX, 1)))
        goto done;

done:
    if (SUCCEEDED(hr))
        IMFMediaType_AddRef((*type = media_type));

    IMFMediaType_Release(media_type);
    return hr;
}

static HRESULT WINAPI transform_GetOutputAvailableType(IMFTransform *iface, DWORD id, DWORD index,
        IMFMediaType **type)
{
    struct wma_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %lu, index %lu, type %p.\n", iface, id, index, type);

    EnterCriticalSection(&decoder->cs);
    hr = transform_GetOutputAvailableType_locked(decoder, id, index, type);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_SetInputType_locked(struct wma_decoder *decoder, DWORD id, IMFMediaType *type, DWORD flags)
{
    MF_ATTRIBUTE_TYPE item_type;
    UINT32 block_alignment;
    GUID major, subtype;
    HRESULT hr;
    ULONG i;

    if (id)
        return MF_E_INVALIDSTREAMNUMBER;

    if (!type)
    {
        winedmo_audio_decoder_destroy(&decoder->decoder);
        MoFreeMediaType(&decoder->output_type);
        memset(&decoder->output_type, 0, sizeof(decoder->output_type));
        MoFreeMediaType(&decoder->input_type);
        memset(&decoder->input_type, 0, sizeof(decoder->input_type));
        decoder->input_buf_size = 0;
        decoder->output_buf_size = 0;
        return S_OK;
    }

    if (FAILED(hr = IMFMediaType_GetGUID(type, &MF_MT_MAJOR_TYPE, &major)) ||
        FAILED(hr = IMFMediaType_GetGUID(type, &MF_MT_SUBTYPE, &subtype)))
        return hr;

    if (!IsEqualGUID(&major, &MFMediaType_Audio))
        return MF_E_INVALIDMEDIATYPE;

    for (i = 0; i < ARRAY_SIZE(wma_decoder_input_types); ++i)
        if (IsEqualGUID(&subtype, wma_decoder_input_types[i]))
            break;
    if (i == ARRAY_SIZE(wma_decoder_input_types))
        return MF_E_INVALIDMEDIATYPE;

    if (FAILED(IMFMediaType_GetItemType(type, &MF_MT_USER_DATA, &item_type)) ||
        item_type != MF_ATTRIBUTE_BLOB)
        return MF_E_INVALIDMEDIATYPE;
    if (FAILED(IMFMediaType_GetUINT32(type, &MF_MT_AUDIO_BLOCK_ALIGNMENT, &block_alignment)))
        return MF_E_INVALIDMEDIATYPE;
    if (FAILED(IMFMediaType_GetItemType(type, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &item_type)) ||
        item_type != MF_ATTRIBUTE_UINT32)
        return MF_E_INVALIDMEDIATYPE;
    if (FAILED(IMFMediaType_GetItemType(type, &MF_MT_AUDIO_NUM_CHANNELS, &item_type)) ||
        item_type != MF_ATTRIBUTE_UINT32)
        return MF_E_INVALIDMEDIATYPE;
    if (flags & MFT_SET_TYPE_TEST_ONLY)
        return S_OK;

    winedmo_audio_decoder_destroy(&decoder->decoder);
    MoFreeMediaType(&decoder->output_type);
    memset(&decoder->output_type, 0, sizeof(decoder->output_type));
    MoFreeMediaType(&decoder->input_type);
    memset(&decoder->input_type, 0, sizeof(decoder->input_type));

    if (SUCCEEDED(hr = MFInitAMMediaTypeFromMFMediaType(type, GUID_NULL, (AM_MEDIA_TYPE *)&decoder->input_type)))
        decoder->input_buf_size = block_alignment;

    return hr;
}

static HRESULT WINAPI transform_SetInputType(IMFTransform *iface, DWORD id, IMFMediaType *type, DWORD flags)
{
    struct wma_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %lu, type %p, flags %#lx.\n", iface, id, type, flags);

    EnterCriticalSection(&decoder->cs);
    hr = transform_SetInputType_locked(decoder, id, type, flags);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_SetOutputType_locked(struct wma_decoder *decoder, DWORD id, IMFMediaType *type, DWORD flags)
{
    UINT32 channel_count, block_alignment;
    MF_ATTRIBUTE_TYPE item_type;
    GUID major, subtype;
    HRESULT hr;
    ULONG i;

    if (id)
        return MF_E_INVALIDSTREAMNUMBER;

    if (!type)
    {
        winedmo_audio_decoder_destroy(&decoder->decoder);
        MoFreeMediaType(&decoder->output_type);
        memset(&decoder->output_type, 0, sizeof(decoder->output_type));
        decoder->output_buf_size = 0;
        return S_OK;
    }

    if (IsEqualGUID(&decoder->input_type.majortype, &GUID_NULL))
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    if (FAILED(hr = IMFMediaType_GetGUID(type, &MF_MT_MAJOR_TYPE, &major)) ||
        FAILED(hr = IMFMediaType_GetGUID(type, &MF_MT_SUBTYPE, &subtype)))
        return hr;

    if (!IsEqualGUID(&major, &MFMediaType_Audio))
        return MF_E_INVALIDMEDIATYPE;

    for (i = 0; i < ARRAY_SIZE(wma_decoder_output_types); ++i)
        if (IsEqualGUID(&subtype, wma_decoder_output_types[i]))
            break;
    if (i == ARRAY_SIZE(wma_decoder_output_types))
        return MF_E_INVALIDMEDIATYPE;

    if (FAILED(IMFMediaType_GetItemType(type, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, &item_type)) ||
        item_type != MF_ATTRIBUTE_UINT32)
        return MF_E_INVALIDMEDIATYPE;
    if (FAILED(IMFMediaType_GetItemType(type, &MF_MT_AUDIO_BITS_PER_SAMPLE, &item_type)) ||
        item_type != MF_ATTRIBUTE_UINT32)
        return MF_E_INVALIDMEDIATYPE;
    if (FAILED(IMFMediaType_GetUINT32(type, &MF_MT_AUDIO_NUM_CHANNELS, &channel_count)))
        return MF_E_INVALIDMEDIATYPE;
    if (FAILED(IMFMediaType_GetItemType(type, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &item_type)) ||
        item_type != MF_ATTRIBUTE_UINT32)
        return MF_E_INVALIDMEDIATYPE;
    if (FAILED(IMFMediaType_GetUINT32(type, &MF_MT_AUDIO_BLOCK_ALIGNMENT, &block_alignment)))
        return MF_E_INVALIDMEDIATYPE;
    if (flags & MFT_SET_TYPE_TEST_ONLY)
        return S_OK;

    MoFreeMediaType(&decoder->output_type);
    memset(&decoder->output_type, 0, sizeof(decoder->output_type));

    if (FAILED(hr = MFInitAMMediaTypeFromMFMediaType(type, GUID_NULL, (AM_MEDIA_TYPE *)&decoder->output_type)))
        return hr;

    decoder->output_buf_size = 1024 * block_alignment * channel_count;
    if (decoder->output_buf_size < 0x10000)
        decoder->output_buf_size = 0x10000;

    if (FAILED(hr = try_create_decoder(decoder)))
        goto failed;

    return S_OK;

failed:
    MoFreeMediaType(&decoder->output_type);
    memset(&decoder->output_type, 0, sizeof(decoder->output_type));
    return hr;
}

static HRESULT WINAPI transform_SetOutputType(IMFTransform *iface, DWORD id, IMFMediaType *type, DWORD flags)
{
    struct wma_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %lu, type %p, flags %#lx.\n", iface, id, type, flags);

    EnterCriticalSection(&decoder->cs);
    hr = transform_SetOutputType_locked(decoder, id, type, flags);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_GetInputCurrentType_locked(struct wma_decoder *decoder, DWORD id, IMFMediaType **type)
{
    if (id)
        return MF_E_INVALIDSTREAMNUMBER;
    if (IsEqualGUID(&decoder->input_type.majortype, &GUID_NULL))
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    return MFCreateMediaTypeFromRepresentation(AM_MEDIA_TYPE_REPRESENTATION, &decoder->input_type, type);
}

static HRESULT WINAPI transform_GetInputCurrentType(IMFTransform *iface, DWORD id, IMFMediaType **type)
{
    struct wma_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %lu, type %p.\n", iface, id, type);

    EnterCriticalSection(&decoder->cs);
    hr = transform_GetInputCurrentType_locked(decoder, id, type);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_GetOutputCurrentType_locked(struct wma_decoder *decoder, DWORD id, IMFMediaType **type)
{
    if (id)
        return MF_E_INVALIDSTREAMNUMBER;
    if (IsEqualGUID(&decoder->output_type.majortype, &GUID_NULL))
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    return MFCreateMediaTypeFromRepresentation(AM_MEDIA_TYPE_REPRESENTATION, &decoder->output_type, type);
}

static HRESULT WINAPI transform_GetOutputCurrentType(IMFTransform *iface, DWORD id, IMFMediaType **type)
{
    struct wma_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %lu, type %p.\n", iface, id, type);

    EnterCriticalSection(&decoder->cs);
    hr = transform_GetOutputCurrentType_locked(decoder, id, type);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_GetInputStatus_locked(struct wma_decoder *decoder, DWORD id, DWORD *flags)
{
    if (id)
        return MF_E_INVALIDSTREAMNUMBER;
    if (!decoder->decoder.handle)
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    *flags = MFT_INPUT_STATUS_ACCEPT_DATA;
    return S_OK;
}

static HRESULT WINAPI transform_GetInputStatus(IMFTransform *iface, DWORD id, DWORD *flags)
{
    struct wma_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %lu, flags %p.\n", iface, id, flags);

    EnterCriticalSection(&decoder->cs);
    hr = transform_GetInputStatus_locked(decoder, id, flags);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT WINAPI transform_GetOutputStatus(IMFTransform *iface, DWORD *flags)
{
    FIXME("iface %p, flags %p stub!\n", iface, flags);
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_SetOutputBounds(IMFTransform *iface, LONGLONG lower, LONGLONG upper)
{
    TRACE("iface %p, lower %I64d, upper %I64d.\n", iface, lower, upper);
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_ProcessEvent(IMFTransform *iface, DWORD id, IMFMediaEvent *event)
{
    FIXME("iface %p, id %lu, event %p stub!\n", iface, id, event);
    return E_NOTIMPL;
}

static HRESULT transform_ProcessMessage_locked(struct wma_decoder *decoder, MFT_MESSAGE_TYPE message,
        ULONG_PTR param)
{
    if (!decoder->decoder.handle)
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    switch (message)
    {
    case MFT_MESSAGE_COMMAND_DRAIN:
        return winedmo_audio_decoder_drain(decoder->decoder) ? E_FAIL : S_OK;

    case MFT_MESSAGE_COMMAND_FLUSH:
        return winedmo_audio_decoder_flush(decoder->decoder) ? E_FAIL : S_OK;

    case MFT_MESSAGE_NOTIFY_BEGIN_STREAMING:
    case MFT_MESSAGE_NOTIFY_END_STREAMING:
    case MFT_MESSAGE_NOTIFY_START_OF_STREAM:
    case MFT_MESSAGE_NOTIFY_END_OF_STREAM:
        return S_OK;

    default:
        FIXME("Ignoring message %#x.\n", message);
        return S_OK;
    }
}

static HRESULT WINAPI transform_ProcessMessage(IMFTransform *iface, MFT_MESSAGE_TYPE message, ULONG_PTR param)
{
    struct wma_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, message %#x, param %p.\n", iface, message, (void *)param);

    EnterCriticalSection(&decoder->cs);
    hr = transform_ProcessMessage_locked(decoder, message, param);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_ProcessInput_locked(struct wma_decoder *decoder, DWORD id, IMFSample *sample, DWORD flags)
{
    struct winedmo_decoder_packet pkt = {0};
    MFT_INPUT_STREAM_INFO info;
    IMFMediaBuffer *buffer = NULL;
    BYTE *data = NULL;
    DWORD total_length = 0, cur_len = 0;
    LONGLONG sample_time = 0, sample_dur = 0;
    UINT32 discontinuity = 0;
    NTSTATUS status;
    HRESULT hr;

    if (id)
        return MF_E_INVALIDSTREAMNUMBER;
    if (!decoder->decoder.handle)
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    if (!sample)
        return E_POINTER;

    if (FAILED(hr = transform_GetInputStreamInfo_locked(decoder, 0, &info))
            || FAILED(hr = IMFSample_GetTotalLength(sample, &total_length)))
        return hr;

    /* WMA transform uses fixed size input samples and ignores samples with invalid sizes */
    if (info.cbSize && (total_length % info.cbSize))
        return S_OK;

    if (FAILED(hr = IMFSample_ConvertToContiguousBuffer(sample, &buffer)))
        return hr;

    if (FAILED(hr = IMFMediaBuffer_Lock(buffer, &data, NULL, &cur_len)))
    {
        IMFMediaBuffer_Release(buffer);
        return hr;
    }

    pkt.data = data;
    pkt.size = cur_len;
    if (SUCCEEDED(IMFSample_GetSampleTime(sample, &sample_time)))
    {
        pkt.flags |= WINEDMO_DECODER_PKT_FLAG_HAS_PTS;
        pkt.pts = sample_time;
    }
    if (SUCCEEDED(IMFSample_GetSampleDuration(sample, &sample_dur)))
        pkt.duration = sample_dur;
    if (SUCCEEDED(IMFSample_GetUINT32(sample, &MFSampleExtension_Discontinuity, &discontinuity)) && discontinuity)
        pkt.flags |= WINEDMO_DECODER_PKT_FLAG_DISCONTINUITY;

    status = winedmo_audio_decoder_process_input(decoder->decoder, &pkt);
    IMFMediaBuffer_Unlock(buffer);
    IMFMediaBuffer_Release(buffer);

    return status ? E_FAIL : S_OK;
}

static HRESULT WINAPI transform_ProcessInput(IMFTransform *iface, DWORD id, IMFSample *sample, DWORD flags)
{
    struct wma_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %lu, sample %p, flags %#lx.\n", iface, id, sample, flags);

    EnterCriticalSection(&decoder->cs);
    hr = transform_ProcessInput_locked(decoder, id, sample, flags);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_ProcessOutput_locked(struct wma_decoder *decoder, DWORD flags, DWORD count,
        MFT_OUTPUT_DATA_BUFFER *samples, DWORD *status)
{
    struct winedmo_decoder_output_info info = {0};
    IMFMediaBuffer *buffer = NULL;
    BYTE *data = NULL;
    DWORD max_len = 0;
    NTSTATUS ntstatus;
    HRESULT hr;

    if (count != 1)
        return E_INVALIDARG;

    if (!decoder->decoder.handle)
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    *status = samples->dwStatus = 0;
    if (!samples->pSample)
    {
        samples[0].dwStatus = MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE;
        return MF_E_TRANSFORM_NEED_MORE_INPUT;
    }

    if (FAILED(hr = IMFSample_GetBufferByIndex(samples->pSample, 0, &buffer)))
        return hr;

    if (FAILED(hr = IMFMediaBuffer_Lock(buffer, &data, &max_len, NULL)))
    {
        IMFMediaBuffer_Release(buffer);
        return hr;
    }

    ntstatus = winedmo_audio_decoder_process_output(decoder->decoder, data, max_len, &info);
    IMFMediaBuffer_Unlock(buffer);

    if (ntstatus == STATUS_NO_MORE_ENTRIES)
    {
        IMFMediaBuffer_SetCurrentLength(buffer, 0);
        IMFMediaBuffer_Release(buffer);
        samples->dwStatus = MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE;
        return MF_E_TRANSFORM_NEED_MORE_INPUT;
    }
    if (ntstatus == STATUS_BUFFER_TOO_SMALL)
    {
        IMFMediaBuffer_SetCurrentLength(buffer, 0);
        IMFMediaBuffer_Release(buffer);
        return MF_E_BUFFERTOOSMALL;
    }
    if (ntstatus)
    {
        IMFMediaBuffer_SetCurrentLength(buffer, 0);
        IMFMediaBuffer_Release(buffer);
        samples->dwStatus = MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE;
        return E_FAIL;
    }

    IMFMediaBuffer_SetCurrentLength(buffer, info.size);
    IMFMediaBuffer_Release(buffer);

    if (info.flags & WINEDMO_DECODER_OUT_FLAG_HAS_PTS)
        IMFSample_SetSampleTime(samples->pSample, info.pts);
    IMFSample_SetSampleDuration(samples->pSample, info.duration);
    IMFSample_SetUINT32(samples->pSample, &MFSampleExtension_CleanPoint, 1);

    if (info.remaining)
        samples->dwStatus |= MFT_OUTPUT_DATA_BUFFER_INCOMPLETE;

    return S_OK;
}

static HRESULT WINAPI transform_ProcessOutput(IMFTransform *iface, DWORD flags, DWORD count,
        MFT_OUTPUT_DATA_BUFFER *samples, DWORD *status)
{
    struct wma_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, flags %#lx, count %lu, samples %p, status %p.\n", iface, flags, count, samples, status);

    EnterCriticalSection(&decoder->cs);
    hr = transform_ProcessOutput_locked(decoder, flags, count, samples, status);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static const IMFTransformVtbl transform_vtbl =
{
    transform_QueryInterface,
    transform_AddRef,
    transform_Release,
    transform_GetStreamLimits,
    transform_GetStreamCount,
    transform_GetStreamIDs,
    transform_GetInputStreamInfo,
    transform_GetOutputStreamInfo,
    transform_GetAttributes,
    transform_GetInputStreamAttributes,
    transform_GetOutputStreamAttributes,
    transform_DeleteInputStream,
    transform_AddInputStreams,
    transform_GetInputAvailableType,
    transform_GetOutputAvailableType,
    transform_SetInputType,
    transform_SetOutputType,
    transform_GetInputCurrentType,
    transform_GetOutputCurrentType,
    transform_GetInputStatus,
    transform_GetOutputStatus,
    transform_SetOutputBounds,
    transform_ProcessEvent,
    transform_ProcessMessage,
    transform_ProcessInput,
    transform_ProcessOutput,
};

static inline struct wma_decoder *impl_from_IMediaObject(IMediaObject *iface)
{
    return CONTAINING_RECORD(iface, struct wma_decoder, IMediaObject_iface);
}

static HRESULT WINAPI media_object_QueryInterface(IMediaObject *iface, REFIID iid, void **obj)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    return IUnknown_QueryInterface(decoder->outer, iid, obj);
}

static ULONG WINAPI media_object_AddRef(IMediaObject *iface)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    return IUnknown_AddRef(decoder->outer);
}

static ULONG WINAPI media_object_Release(IMediaObject *iface)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    return IUnknown_Release(decoder->outer);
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
    if (IsEqualGUID(&decoder->input_type.majortype, &GUID_NULL))
        return DMO_E_TYPE_NOT_SET;
    if (!type)
        return S_OK;

    if (FAILED(hr = MFCreateMediaTypeFromRepresentation(AM_MEDIA_TYPE_REPRESENTATION,
            &decoder->input_type, &media_type)))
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

    EnterCriticalSection(&decoder->cs);
    hr = media_object_GetOutputType_locked(decoder, index, type_index, type);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT media_object_SetInputType_locked(struct wma_decoder *decoder, DWORD index,
        const DMO_MEDIA_TYPE *type, DWORD flags)
{
    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;

    if (flags & DMO_SET_TYPEF_CLEAR)
    {
        if (flags != DMO_SET_TYPEF_CLEAR)
            return E_INVALIDARG;
        MoFreeMediaType(&decoder->input_type);
        memset(&decoder->input_type, 0, sizeof(decoder->input_type));
        winedmo_audio_decoder_destroy(&decoder->decoder);
        return S_OK;
    }
    if (!type)
        return E_POINTER;
    if (flags & ~DMO_SET_TYPEF_TEST_ONLY)
        return E_INVALIDARG;

    if (!IsEqualGUID(&type->majortype, &MEDIATYPE_Audio))
        return DMO_E_TYPE_NOT_ACCEPTED;

    {
        unsigned int i;
        for (i = 0; i < ARRAY_SIZE(wma_decoder_input_types); ++i)
            if (IsEqualGUID(&type->subtype, wma_decoder_input_types[i]))
                break;
        if (i == ARRAY_SIZE(wma_decoder_input_types))
            return DMO_E_TYPE_NOT_ACCEPTED;
    }

    if (flags & DMO_SET_TYPEF_TEST_ONLY)
        return S_OK;

    MoFreeMediaType(&decoder->input_type);
    memset(&decoder->input_type, 0, sizeof(decoder->input_type));
    if (FAILED(MoCopyMediaType(&decoder->input_type, type)))
        return E_OUTOFMEMORY;

    winedmo_audio_decoder_destroy(&decoder->decoder);

    return S_OK;
}

static HRESULT WINAPI media_object_SetInputType(IMediaObject *iface, DWORD index,
        const DMO_MEDIA_TYPE *type, DWORD flags)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, type %p, flags %#lx.\n", iface, index, type, flags);

    EnterCriticalSection(&decoder->cs);
    hr = media_object_SetInputType_locked(decoder, index, type, flags);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT media_object_SetOutputType_locked(struct wma_decoder *decoder, DWORD index,
        const DMO_MEDIA_TYPE *type, DWORD flags)
{
    struct winedmo_decoder new_decoder = {0};
    unsigned int i;
    HRESULT hr;

    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;

    if (flags & DMO_SET_TYPEF_CLEAR)
    {
        if (flags != DMO_SET_TYPEF_CLEAR)
            return E_INVALIDARG;
        MoFreeMediaType(&decoder->output_type);
        memset(&decoder->output_type, 0, sizeof(decoder->output_type));
        winedmo_audio_decoder_destroy(&decoder->decoder);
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

    if (IsEqualGUID(&decoder->input_type.majortype, &GUID_NULL))
        return DMO_E_TYPE_NOT_SET;

    if (!IsEqualGUID(&type->formattype, &FORMAT_WaveFormatEx))
        return DMO_E_TYPE_NOT_ACCEPTED;

    if (!decoder->input_type.pbFormat || !type->pbFormat ||
        ((WAVEFORMATEX *)decoder->input_type.pbFormat)->nChannels !=
            ((WAVEFORMATEX *)type->pbFormat)->nChannels)
        return DMO_E_TYPE_NOT_ACCEPTED;

    if (FAILED(hr = create_winedmo_decoder(&decoder->input_type, type, &new_decoder)))
        return DMO_E_TYPE_NOT_ACCEPTED;

    if (flags & DMO_SET_TYPEF_TEST_ONLY)
    {
        winedmo_audio_decoder_destroy(&new_decoder);
        return S_OK;
    }

    MoFreeMediaType(&decoder->output_type);
    memset(&decoder->output_type, 0, sizeof(decoder->output_type));
    if (FAILED(hr = MoCopyMediaType(&decoder->output_type, type)))
    {
        winedmo_audio_decoder_destroy(&new_decoder);
        return hr;
    }

    winedmo_audio_decoder_destroy(&decoder->decoder);
    decoder->decoder = new_decoder;

    return S_OK;
}

static HRESULT WINAPI media_object_SetOutputType(IMediaObject *iface, DWORD index,
        const DMO_MEDIA_TYPE *type, DWORD flags)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, type %p, flags %#lx.\n", iface, index, type, flags);

    EnterCriticalSection(&decoder->cs);
    hr = media_object_SetOutputType_locked(decoder, index, type, flags);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT media_object_GetInputCurrentType_locked(struct wma_decoder *decoder, DWORD index, DMO_MEDIA_TYPE *type)
{
    if (index)
        return DMO_E_INVALIDSTREAMINDEX;
    if (IsEqualGUID(&decoder->input_type.majortype, &GUID_NULL))
        return DMO_E_TYPE_NOT_SET;
    if (!type)
        return E_POINTER;
    return MoCopyMediaType(type, &decoder->input_type);
}

static HRESULT WINAPI media_object_GetInputCurrentType(IMediaObject *iface, DWORD index, DMO_MEDIA_TYPE *type)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, type %p.\n", iface, index, type);

    EnterCriticalSection(&decoder->cs);
    hr = media_object_GetInputCurrentType_locked(decoder, index, type);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT media_object_GetOutputCurrentType_locked(struct wma_decoder *decoder, DWORD index, DMO_MEDIA_TYPE *type)
{
    if (index)
        return DMO_E_INVALIDSTREAMINDEX;
    if (IsEqualGUID(&decoder->output_type.majortype, &GUID_NULL))
        return DMO_E_TYPE_NOT_SET;
    if (!type)
        return E_POINTER;
    return MoCopyMediaType(type, &decoder->output_type);
}

static HRESULT WINAPI media_object_GetOutputCurrentType(IMediaObject *iface, DWORD index, DMO_MEDIA_TYPE *type)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, type %p.\n", iface, index, type);

    EnterCriticalSection(&decoder->cs);
    hr = media_object_GetOutputCurrentType_locked(decoder, index, type);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT media_object_GetInputSizeInfo_locked(struct wma_decoder *decoder, DWORD index, DWORD *size,
        DWORD *lookahead, DWORD *alignment)
{
    if (!size || !lookahead || !alignment)
        return E_POINTER;
    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;
    if (IsEqualGUID(&decoder->input_type.majortype, &GUID_NULL))
        return DMO_E_TYPE_NOT_SET;

    *size = decoder->input_type.pbFormat ? ((WAVEFORMATEX *)decoder->input_type.pbFormat)->nBlockAlign : 0;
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

    EnterCriticalSection(&decoder->cs);
    hr = media_object_GetInputSizeInfo_locked(decoder, index, size, lookahead, alignment);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT media_object_GetOutputSizeInfo_locked(struct wma_decoder *decoder, DWORD index, DWORD *size,
        DWORD *alignment)
{
    if (!size || !alignment)
        return E_POINTER;
    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;
    if (IsEqualGUID(&decoder->output_type.majortype, &GUID_NULL))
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

    EnterCriticalSection(&decoder->cs);
    hr = media_object_GetOutputSizeInfo_locked(decoder, index, size, alignment);
    LeaveCriticalSection(&decoder->cs);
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

static HRESULT media_object_Flush_locked(struct wma_decoder *decoder)
{
    if (!decoder->decoder.handle)
        return DMO_E_TYPE_NOT_SET;

    return winedmo_audio_decoder_flush(decoder->decoder) ? E_FAIL : S_OK;
}

static HRESULT WINAPI media_object_Flush(IMediaObject *iface)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p.\n", iface);

    EnterCriticalSection(&decoder->cs);
    hr = media_object_Flush_locked(decoder);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT media_object_Discontinuity_locked(struct wma_decoder *decoder, DWORD index)
{
    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;

    if (decoder->decoder.handle)
        winedmo_audio_decoder_drain(decoder->decoder);

    return S_OK;
}

static HRESULT WINAPI media_object_Discontinuity(IMediaObject *iface, DWORD index)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu.\n", iface, index);

    EnterCriticalSection(&decoder->cs);
    hr = media_object_Discontinuity_locked(decoder, index);
    LeaveCriticalSection(&decoder->cs);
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

static HRESULT media_object_GetInputStatus_locked(struct wma_decoder *decoder, DWORD index, DWORD *flags)
{
    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;
    if (!flags)
        return E_POINTER;
    if (!decoder->decoder.handle)
        return DMO_E_TYPE_NOT_SET;

    *flags = DMO_INPUT_STATUSF_ACCEPT_DATA;
    return S_OK;
}

static HRESULT WINAPI media_object_GetInputStatus(IMediaObject *iface, DWORD index, DWORD *flags)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, flags %p.\n", iface, index, flags);

    EnterCriticalSection(&decoder->cs);
    hr = media_object_GetInputStatus_locked(decoder, index, flags);
    LeaveCriticalSection(&decoder->cs);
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
    if (!decoder->decoder.handle)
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

    status = winedmo_audio_decoder_process_input(decoder->decoder, &pkt);
    return status ? E_FAIL : S_OK;
}

static HRESULT WINAPI media_object_ProcessInput(IMediaObject *iface, DWORD index,
        IMediaBuffer *buffer, DWORD flags, REFERENCE_TIME timestamp, REFERENCE_TIME timelength)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, buffer %p, flags %#lx, timestamp %s, timelength %s.\n", iface,
             index, buffer, flags, wine_dbgstr_longlong(timestamp), wine_dbgstr_longlong(timelength));

    EnterCriticalSection(&decoder->cs);
    hr = media_object_ProcessInput_locked(decoder, index, buffer, flags, timestamp, timelength);
    LeaveCriticalSection(&decoder->cs);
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

    if (!decoder->decoder.handle)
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
            ntstatus = winedmo_audio_decoder_process_output(decoder->decoder, NULL, 0, &info);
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

    ntstatus = winedmo_audio_decoder_process_output(decoder->decoder, data, max_len, &info);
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

    EnterCriticalSection(&decoder->cs);
    hr = media_object_ProcessOutput_locked(decoder, flags, count, buffers, status);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT WINAPI media_object_Lock(IMediaObject *iface, LONG lock)
{
    struct wma_decoder *decoder = impl_from_IMediaObject(iface);

    TRACE("iface %p, lock %ld.\n", iface, lock);

    if (lock)
        EnterCriticalSection(&decoder->cs);
    else
        LeaveCriticalSection(&decoder->cs);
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

static inline struct wma_decoder *impl_from_IPropertyBag(IPropertyBag *iface)
{
    return CONTAINING_RECORD(iface, struct wma_decoder, IPropertyBag_iface);
}

static HRESULT WINAPI property_bag_QueryInterface(IPropertyBag *iface, REFIID iid, void **out)
{
    struct wma_decoder *filter = impl_from_IPropertyBag(iface);
    return IUnknown_QueryInterface(filter->outer, iid, out);
}

static ULONG WINAPI property_bag_AddRef(IPropertyBag *iface)
{
    struct wma_decoder *filter = impl_from_IPropertyBag(iface);
    return IUnknown_AddRef(filter->outer);
}

static ULONG WINAPI property_bag_Release(IPropertyBag *iface)
{
    struct wma_decoder *filter = impl_from_IPropertyBag(iface);
    return IUnknown_Release(filter->outer);
}

static HRESULT WINAPI property_bag_Read(IPropertyBag *iface, const WCHAR *prop_name, VARIANT *value,
        IErrorLog *error_log)
{
    FIXME("iface %p, prop_name %s, value %p, error_log %p stub!\n", iface, debugstr_w(prop_name), value, error_log);
    return E_NOTIMPL;
}

static HRESULT WINAPI property_bag_Write(IPropertyBag *iface, const WCHAR *prop_name, VARIANT *value)
{
    FIXME("iface %p, prop_name %s, value %p stub!\n", iface, debugstr_w(prop_name), value);
    return S_OK;
}

static const IPropertyBagVtbl property_bag_vtbl =
{
    property_bag_QueryInterface,
    property_bag_AddRef,
    property_bag_Release,
    property_bag_Read,
    property_bag_Write,
};

static HRESULT wma_decoder_create(IUnknown *outer, IUnknown **out)
{
    struct wma_decoder *decoder;

    TRACE("outer %p, out %p.\n", outer, out);

    if (!(decoder = calloc(1, sizeof(*decoder))))
        return E_OUTOFMEMORY;

    decoder->IUnknown_inner.lpVtbl = &unknown_vtbl;
    decoder->IMFTransform_iface.lpVtbl = &transform_vtbl;
    decoder->IMediaObject_iface.lpVtbl = &media_object_vtbl;
    decoder->IPropertyBag_iface.lpVtbl = &property_bag_vtbl;
    decoder->refcount = 1;
    decoder->outer = outer ? outer : &decoder->IUnknown_inner;
    InitializeCriticalSection(&decoder->cs);

    *out = &decoder->IUnknown_inner;
    TRACE("Created decoder %p\n", *out);
    return S_OK;
}

static HRESULT WINAPI wma_decoder_factory_CreateInstance(IClassFactory *iface, IUnknown *outer,
        REFIID riid, void **out)
{
    IUnknown *unk;
    HRESULT hr;

    if (outer && !IsEqualGUID(riid, &IID_IUnknown))
        return E_NOINTERFACE;

    *out = NULL;
    if (FAILED(hr = wma_decoder_create(outer, &unk)))
        return hr;

    hr = IUnknown_QueryInterface(unk, riid, out);
    IUnknown_Release(unk);
    return hr;
}

static HRESULT WINAPI class_factory_QueryInterface(IClassFactory *iface, REFIID riid, void **out)
{
    *out = IsEqualGUID(riid, &IID_IClassFactory) || IsEqualGUID(riid, &IID_IUnknown) ? iface : NULL;
    return *out ? S_OK : E_NOINTERFACE;
}
static ULONG WINAPI class_factory_AddRef(IClassFactory *iface)
{
    return 2;
}
static ULONG WINAPI class_factory_Release(IClassFactory *iface)
{
    return 1;
}
static HRESULT WINAPI class_factory_LockServer(IClassFactory *iface, BOOL dolock)
{
    return S_OK;
}

static const IClassFactoryVtbl wma_decoder_factory_vtbl =
{
    class_factory_QueryInterface,
    class_factory_AddRef,
    class_factory_Release,
    wma_decoder_factory_CreateInstance,
    class_factory_LockServer,
};

static IClassFactory wma_decoder_factory = {&wma_decoder_factory_vtbl};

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
