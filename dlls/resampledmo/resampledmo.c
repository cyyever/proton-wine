/*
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
#include "dshow.h"
#include "mediaerr.h"
#include "ks.h"
#include "ksmedia.h"
#include "mfapi.h"
#include "mferror.h"
#include "mfobjects.h"
#include "mftransform.h"
#include "propsys.h"
#include "rpcproxy.h"
#include "wmcodecdsp.h"

#include "wine/debug.h"
#include "wine/winedmo.h"

WINE_DEFAULT_DEBUG_CHANNEL(dmo);

static const GUID *const audio_formats[] =
{
    &MFAudioFormat_Float,
    &MFAudioFormat_PCM,
};

struct resampler
{
    IUnknown IUnknown_inner;
    IMFTransform IMFTransform_iface;
    IMediaObject IMediaObject_iface;
    IPropertyBag IPropertyBag_iface;
    IPropertyStore IPropertyStore_iface;
    IWMResamplerProps IWMResamplerProps_iface;
    IUnknown *outer;
    LONG refcount;
    CRITICAL_SECTION cs;

    WAVEFORMATEX *input_format;
    MFT_INPUT_STREAM_INFO input_info;
    WAVEFORMATEX *output_format;
    MFT_OUTPUT_STREAM_INFO output_info;

    struct winedmo_audio_resampler resampler;
    BOOL has_timestamp;
    LONGLONG next_timestamp;
};

static HRESULT audio_format_from_wfx(const WAVEFORMATEX *wfx, struct winedmo_audio_format *fmt)
{
    memset(fmt, 0, sizeof(*fmt));

    if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wfx->cbSize >= 22)
    {
        const WAVEFORMATEXTENSIBLE *wfxe = (const WAVEFORMATEXTENSIBLE *)wfx;
        if (IsEqualGUID(&wfxe->SubFormat, &MFAudioFormat_PCM))
            fmt->format_tag = WAVE_FORMAT_PCM;
        else if (IsEqualGUID(&wfxe->SubFormat, &MFAudioFormat_Float))
            fmt->format_tag = WAVE_FORMAT_IEEE_FLOAT;
        else
            return MF_E_INVALIDMEDIATYPE;
        fmt->channel_mask = wfxe->dwChannelMask;
    }
    else if (wfx->wFormatTag == WAVE_FORMAT_PCM || wfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT)
    {
        fmt->format_tag = wfx->wFormatTag;
    }
    else
    {
        return MF_E_INVALIDMEDIATYPE;
    }

    fmt->channels = wfx->nChannels;
    fmt->sample_rate = wfx->nSamplesPerSec;
    fmt->bits_per_sample = wfx->wBitsPerSample;
    return S_OK;
}

static HRESULT try_create_resampler(struct resampler *impl, const WAVEFORMATEX *input_format,
        const WAVEFORMATEX *output_format)
{
    struct winedmo_audio_format in_fmt, out_fmt;
    NTSTATUS status;
    HRESULT hr;

    winedmo_audio_resampler_destroy(&impl->resampler);
    impl->has_timestamp = FALSE;
    impl->next_timestamp = 0;

    if (FAILED(hr = audio_format_from_wfx(input_format, &in_fmt)))
        return hr;
    if (FAILED(hr = audio_format_from_wfx(output_format, &out_fmt)))
        return hr;

    if ((status = winedmo_audio_resampler_create(&in_fmt, &out_fmt, &impl->resampler)))
    {
        WARN("winedmo_audio_resampler_create failed, status %#lx\n", status);
        return MF_E_INVALIDMEDIATYPE;
    }

    return S_OK;
}

static inline struct resampler *impl_from_IUnknown(IUnknown *iface)
{
    return CONTAINING_RECORD(iface, struct resampler, IUnknown_inner);
}

static HRESULT WINAPI unknown_QueryInterface(IUnknown *iface, REFIID iid, void **out)
{
    struct resampler *impl = impl_from_IUnknown(iface);

    TRACE("iface %p, iid %s, out %p.\n", iface, debugstr_guid(iid), out);

    if (IsEqualGUID(iid, &IID_IUnknown))
        *out = &impl->IUnknown_inner;
    else if (IsEqualGUID(iid, &IID_IMFTransform))
        *out = &impl->IMFTransform_iface;
    else if (IsEqualGUID(iid, &IID_IMediaObject))
        *out = &impl->IMediaObject_iface;
    else if (IsEqualIID(iid, &IID_IPropertyBag))
        *out = &impl->IPropertyBag_iface;
    else if (IsEqualIID(iid, &IID_IPropertyStore))
        *out = &impl->IPropertyStore_iface;
    else if (IsEqualIID(iid, &IID_IWMResamplerProps))
        *out = &impl->IWMResamplerProps_iface;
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
    struct resampler *impl = impl_from_IUnknown(iface);
    ULONG refcount = InterlockedIncrement(&impl->refcount);

    TRACE("iface %p increasing refcount to %lu.\n", iface, refcount);
    return refcount;
}

static ULONG WINAPI unknown_Release(IUnknown *iface)
{
    struct resampler *impl = impl_from_IUnknown(iface);
    ULONG refcount = InterlockedDecrement(&impl->refcount);

    TRACE("iface %p decreasing refcount to %lu.\n", iface, refcount);

    if (!refcount)
    {
        winedmo_audio_resampler_destroy(&impl->resampler);
        if (impl->input_format)
            CoTaskMemFree(impl->input_format);
        if (impl->output_format)
            CoTaskMemFree(impl->output_format);
        DeleteCriticalSection(&impl->cs);
        free(impl);
    }

    return refcount;
}

static const IUnknownVtbl unknown_vtbl =
{
    unknown_QueryInterface,
    unknown_AddRef,
    unknown_Release,
};

static struct resampler *impl_from_IMFTransform(IMFTransform *iface)
{
    return CONTAINING_RECORD(iface, struct resampler, IMFTransform_iface);
}

static HRESULT WINAPI transform_QueryInterface(IMFTransform *iface, REFIID iid, void **out)
{
    return IUnknown_QueryInterface(impl_from_IMFTransform(iface)->outer, iid, out);
}

static ULONG WINAPI transform_AddRef(IMFTransform *iface)
{
    return IUnknown_AddRef(impl_from_IMFTransform(iface)->outer);
}

static ULONG WINAPI transform_Release(IMFTransform *iface)
{
    return IUnknown_Release(impl_from_IMFTransform(iface)->outer);
}

static HRESULT WINAPI transform_GetStreamLimits(IMFTransform *iface, DWORD *input_minimum,
        DWORD *input_maximum, DWORD *output_minimum, DWORD *output_maximum)
{
    *input_minimum = *input_maximum = *output_minimum = *output_maximum = 1;
    return S_OK;
}

static HRESULT WINAPI transform_GetStreamCount(IMFTransform *iface, DWORD *inputs, DWORD *outputs)
{
    *inputs = *outputs = 1;
    return S_OK;
}

static HRESULT WINAPI transform_GetStreamIDs(IMFTransform *iface, DWORD input_size, DWORD *inputs,
        DWORD output_size, DWORD *outputs)
{
    return E_NOTIMPL;
}

static HRESULT transform_GetInputStreamInfo_locked(struct resampler *impl, DWORD id,
        MFT_INPUT_STREAM_INFO *info)
{
    if (!impl->input_format || !impl->output_format)
    {
        memset(info, 0, sizeof(*info));
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    }

    *info = impl->input_info;
    return S_OK;
}

static HRESULT WINAPI transform_GetInputStreamInfo(IMFTransform *iface, DWORD id, MFT_INPUT_STREAM_INFO *info)
{
    struct resampler *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = transform_GetInputStreamInfo_locked(impl, id, info);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT transform_GetOutputStreamInfo_locked(struct resampler *impl, DWORD id,
        MFT_OUTPUT_STREAM_INFO *info)
{
    if (!impl->input_format || !impl->output_format)
    {
        memset(info, 0, sizeof(*info));
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    }

    *info = impl->output_info;
    return S_OK;
}

static HRESULT WINAPI transform_GetOutputStreamInfo(IMFTransform *iface, DWORD id, MFT_OUTPUT_STREAM_INFO *info)
{
    struct resampler *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = transform_GetOutputStreamInfo_locked(impl, id, info);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT WINAPI transform_GetAttributes(IMFTransform *iface, IMFAttributes **attributes)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_GetInputStreamAttributes(IMFTransform *iface, DWORD id, IMFAttributes **attributes)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_GetOutputStreamAttributes(IMFTransform *iface, DWORD id, IMFAttributes **attributes)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_DeleteInputStream(IMFTransform *iface, DWORD id)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_AddInputStreams(IMFTransform *iface, DWORD streams, DWORD *ids)
{
    return E_NOTIMPL;
}

static HRESULT get_available_media_type(DWORD index, IMFMediaType **type, BOOL output)
{
    UINT32 sample_size, sample_rate = 48000, block_alignment, channel_count = 2;
    IMFMediaType *media_type;
    const GUID *subtype;
    HRESULT hr;

    *type = NULL;

    if (index >= (output ? 2 : 1) * ARRAY_SIZE(audio_formats))
        return MF_E_NO_MORE_TYPES;
    subtype = audio_formats[index % ARRAY_SIZE(audio_formats)];

    if (FAILED(hr = MFCreateMediaType(&media_type)))
        return hr;

    if (FAILED(hr = IMFMediaType_SetGUID(media_type, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio)))
        goto done;
    if (FAILED(hr = IMFMediaType_SetGUID(media_type, &MF_MT_SUBTYPE, subtype)))
        goto done;
    if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_ALL_SAMPLES_INDEPENDENT, 1)))
        goto done;
    if (index < ARRAY_SIZE(audio_formats))
        goto done;

    if (IsEqualGUID(subtype, &MFAudioFormat_Float))
        sample_size = 32;
    else if (IsEqualGUID(subtype, &MFAudioFormat_PCM))
        sample_size = 16;
    else
    {
        hr = E_NOTIMPL;
        goto done;
    }

    if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_BITS_PER_SAMPLE, sample_size)))
        goto done;
    if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_NUM_CHANNELS, channel_count)))
        goto done;
    if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_SAMPLES_PER_SECOND, sample_rate)))
        goto done;

    block_alignment = sample_size * channel_count / 8;
    if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_BLOCK_ALIGNMENT, block_alignment)))
        goto done;
    if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, sample_rate * block_alignment)))
        goto done;
    if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_PREFER_WAVEFORMATEX, 1)))
        goto done;

done:
    if (SUCCEEDED(hr))
        IMFMediaType_AddRef((*type = media_type));

    IMFMediaType_Release(media_type);
    return hr;
}

static HRESULT WINAPI transform_GetInputAvailableType(IMFTransform *iface, DWORD id, DWORD index,
        IMFMediaType **type)
{
    return get_available_media_type(index, type, FALSE);
}

static HRESULT WINAPI transform_GetOutputAvailableType(IMFTransform *iface, DWORD id, DWORD index,
        IMFMediaType **type)
{
    return get_available_media_type(index, type, TRUE);
}

static HRESULT check_media_type(IMFMediaType *type)
{
    MF_ATTRIBUTE_TYPE item_type;
    GUID major, subtype;
    HRESULT hr;
    ULONG i;

    if (!type)
        return S_OK;

    if (FAILED(hr = IMFMediaType_GetGUID(type, &MF_MT_MAJOR_TYPE, &major)) ||
            FAILED(hr = IMFMediaType_GetGUID(type, &MF_MT_SUBTYPE, &subtype)))
        return MF_E_ATTRIBUTENOTFOUND;

    if (!IsEqualGUID(&major, &MFMediaType_Audio))
        return MF_E_INVALIDMEDIATYPE;

    for (i = 0; i < ARRAY_SIZE(audio_formats); ++i)
        if (IsEqualGUID(&subtype, audio_formats[i]))
            break;
    if (i == ARRAY_SIZE(audio_formats))
        return MF_E_INVALIDMEDIATYPE;

    if (FAILED(IMFMediaType_GetItemType(type, &MF_MT_AUDIO_BITS_PER_SAMPLE, &item_type)) ||
        item_type != MF_ATTRIBUTE_UINT32)
        return MF_E_INVALIDMEDIATYPE;
    if (FAILED(IMFMediaType_GetItemType(type, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, &item_type)) ||
        item_type != MF_ATTRIBUTE_UINT32)
        return MF_E_INVALIDMEDIATYPE;
    if (FAILED(IMFMediaType_GetItemType(type, &MF_MT_AUDIO_NUM_CHANNELS, &item_type)) ||
        item_type != MF_ATTRIBUTE_UINT32)
        return MF_E_INVALIDMEDIATYPE;
    if (FAILED(IMFMediaType_GetItemType(type, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &item_type)) ||
        item_type != MF_ATTRIBUTE_UINT32)
        return MF_E_INVALIDMEDIATYPE;

    return S_OK;
}

static HRESULT transform_SetInputType_locked(struct resampler *impl, DWORD id, IMFMediaType *type, DWORD flags)
{
    WAVEFORMATEX *format;
    UINT32 value;
    HRESULT hr;

    if (FAILED(hr = check_media_type(type)))
        return hr;
    if (type && FAILED(hr = IMFMediaType_GetUINT32(type, &MF_MT_AUDIO_BLOCK_ALIGNMENT, &value)))
        return MF_E_INVALIDMEDIATYPE;
    if (flags & MFT_SET_TYPE_TEST_ONLY)
        return S_OK;

    if (impl->input_format)
    {
        CoTaskMemFree(impl->input_format);
        impl->input_format = NULL;
    }
    winedmo_audio_resampler_destroy(&impl->resampler);

    if (type && SUCCEEDED(hr = MFCreateWaveFormatExFromMFMediaType(type, &format, &value, 0)))
    {
        format->nBlockAlign = format->wBitsPerSample * format->nChannels / 8;
        format->nAvgBytesPerSec = format->nSamplesPerSec * format->nBlockAlign;
        impl->input_info.cbSize = format->nBlockAlign;
        impl->input_format = format;

        if (impl->output_format && FAILED(hr = try_create_resampler(impl, impl->input_format, impl->output_format)))
        {
            CoTaskMemFree(impl->input_format);
            impl->input_format = NULL;
        }
    }

    return hr;
}

static HRESULT WINAPI transform_SetInputType(IMFTransform *iface, DWORD id, IMFMediaType *type, DWORD flags)
{
    struct resampler *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, type %p, flags %#lx.\n", iface, id, type, flags);

    EnterCriticalSection(&impl->cs);
    hr = transform_SetInputType_locked(impl, id, type, flags);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT transform_SetOutputType_locked(struct resampler *impl, DWORD id, IMFMediaType *type, DWORD flags)
{
    WAVEFORMATEX *format;
    UINT32 value;
    HRESULT hr;

    if (!impl->input_format)
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    if (FAILED(hr = check_media_type(type)))
        return hr;
    if (type && FAILED(hr = IMFMediaType_GetUINT32(type, &MF_MT_AUDIO_BLOCK_ALIGNMENT, &value)))
        return MF_E_INVALIDMEDIATYPE;
    if (flags & MFT_SET_TYPE_TEST_ONLY)
        return S_OK;

    if (impl->output_format)
    {
        CoTaskMemFree(impl->output_format);
        impl->output_format = NULL;
    }
    winedmo_audio_resampler_destroy(&impl->resampler);

    if (type && SUCCEEDED(hr = MFCreateWaveFormatExFromMFMediaType(type, &format, &value, 0)))
    {
        format->nBlockAlign = format->wBitsPerSample * format->nChannels / 8;
        format->nAvgBytesPerSec = format->nSamplesPerSec * format->nBlockAlign;

        if (FAILED(hr = try_create_resampler(impl, impl->input_format, format)))
            CoTaskMemFree(format);
        else
        {
            impl->output_info.cbSize = format->nBlockAlign;
            impl->output_format = format;
        }
    }

    return hr;
}

static HRESULT WINAPI transform_SetOutputType(IMFTransform *iface, DWORD id, IMFMediaType *type, DWORD flags)
{
    struct resampler *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, type %p, flags %#lx.\n", iface, id, type, flags);

    EnterCriticalSection(&impl->cs);
    hr = transform_SetOutputType_locked(impl, id, type, flags);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT transform_GetInputCurrentType_locked(struct resampler *impl, DWORD id, IMFMediaType **type)
{
    if (id != 0)
        return MF_E_INVALIDSTREAMNUMBER;
    if (!impl->input_format)
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    return MFCreateAudioMediaType(impl->input_format, (IMFAudioMediaType **)type);
}

static HRESULT WINAPI transform_GetInputCurrentType(IMFTransform *iface, DWORD id, IMFMediaType **type)
{
    struct resampler *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = transform_GetInputCurrentType_locked(impl, id, type);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT transform_GetOutputCurrentType_locked(struct resampler *impl, DWORD id, IMFMediaType **type)
{
    if (id != 0)
        return MF_E_INVALIDSTREAMNUMBER;
    if (!impl->output_format)
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    return MFCreateAudioMediaType(impl->output_format, (IMFAudioMediaType **)type);
}

static HRESULT WINAPI transform_GetOutputCurrentType(IMFTransform *iface, DWORD id, IMFMediaType **type)
{
    struct resampler *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = transform_GetOutputCurrentType_locked(impl, id, type);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT transform_GetInputStatus_locked(struct resampler *impl, DWORD id, DWORD *flags)
{
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!impl->input_format) return MF_E_TRANSFORM_TYPE_NOT_SET;
    *flags = MFT_INPUT_STATUS_ACCEPT_DATA;
    return S_OK;
}

static HRESULT WINAPI transform_GetInputStatus(IMFTransform *iface, DWORD id, DWORD *flags)
{
    struct resampler *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = transform_GetInputStatus_locked(impl, id, flags);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT transform_GetOutputStatus_locked(struct resampler *impl, DWORD *flags)
{
    if (!impl->output_format) return MF_E_TRANSFORM_TYPE_NOT_SET;
    *flags = 0;
    return S_OK;
}

static HRESULT WINAPI transform_GetOutputStatus(IMFTransform *iface, DWORD *flags)
{
    struct resampler *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = transform_GetOutputStatus_locked(impl, flags);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT WINAPI transform_SetOutputBounds(IMFTransform *iface, LONGLONG lower, LONGLONG upper)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_ProcessEvent(IMFTransform *iface, DWORD id, IMFMediaEvent *event)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_ProcessMessage(IMFTransform *iface, MFT_MESSAGE_TYPE message, ULONG_PTR param)
{
    struct resampler *impl = impl_from_IMFTransform(iface);

    TRACE("iface %p, message %#x, param %#Ix.\n", iface, message, param);

    EnterCriticalSection(&impl->cs);
    if (impl->resampler.handle)
    {
        if (message == MFT_MESSAGE_COMMAND_DRAIN)
            winedmo_audio_resampler_drain(impl->resampler);
        else if (message == MFT_MESSAGE_COMMAND_FLUSH)
        {
            winedmo_audio_resampler_flush(impl->resampler);
            impl->has_timestamp = FALSE;
            impl->next_timestamp = 0;
        }
    }
    LeaveCriticalSection(&impl->cs);

    return S_OK;
}

static HRESULT transform_ProcessInput_locked(struct resampler *impl, DWORD id, IMFSample *sample, DWORD flags)
{
    IMFMediaBuffer *buf = NULL;
    BYTE *data = NULL;
    DWORD len = 0;
    LONGLONG sample_time;
    NTSTATUS status;
    HRESULT hr;

    if (id != 0)
        return MF_E_INVALIDSTREAMNUMBER;
    if (!impl->resampler.handle)
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    if (!sample)
        return E_POINTER;

    if (!impl->has_timestamp && SUCCEEDED(IMFSample_GetSampleTime(sample, &sample_time)))
    {
        impl->has_timestamp = TRUE;
        impl->next_timestamp = sample_time;
    }

    if (FAILED(hr = IMFSample_ConvertToContiguousBuffer(sample, &buf)))
        return hr;
    if (FAILED(hr = IMFMediaBuffer_Lock(buf, &data, NULL, &len)))
    {
        IMFMediaBuffer_Release(buf);
        return hr;
    }

    status = winedmo_audio_resampler_push(impl->resampler, data, len);
    IMFMediaBuffer_Unlock(buf);
    IMFMediaBuffer_Release(buf);

    return status ? E_FAIL : S_OK;
}

static HRESULT WINAPI transform_ProcessInput(IMFTransform *iface, DWORD id, IMFSample *sample, DWORD flags)
{
    struct resampler *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, sample %p, flags %#lx.\n", iface, id, sample, flags);

    EnterCriticalSection(&impl->cs);
    hr = transform_ProcessInput_locked(impl, id, sample, flags);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT transform_ProcessOutput_locked(struct resampler *impl, DWORD flags, DWORD count,
        MFT_OUTPUT_DATA_BUFFER *samples, DWORD *status)
{
    IMFMediaBuffer *dst_buf = NULL;
    BYTE *dst_data = NULL;
    DWORD dst_max = 0;
    UINT32 out_size = 0, remaining = 0;
    NTSTATUS ntstatus;
    HRESULT hr;

    if (count != 1 || !samples || !status)
        return E_INVALIDARG;
    if (!impl->resampler.handle)
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    *status = samples->dwStatus = 0;
    if (!samples->pSample)
    {
        samples->dwStatus = MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE;
        return MF_E_TRANSFORM_NEED_MORE_INPUT;
    }

    if (FAILED(hr = IMFSample_GetBufferByIndex(samples->pSample, 0, &dst_buf)))
        return hr;
    if (FAILED(hr = IMFMediaBuffer_Lock(dst_buf, &dst_data, &dst_max, NULL)))
    {
        IMFMediaBuffer_Release(dst_buf);
        return hr;
    }

    ntstatus = winedmo_audio_resampler_pull(impl->resampler, dst_data, dst_max, &out_size, &remaining);
    IMFMediaBuffer_Unlock(dst_buf);

    if (ntstatus == STATUS_NO_MORE_ENTRIES)
    {
        IMFMediaBuffer_SetCurrentLength(dst_buf, 0);
        IMFMediaBuffer_Release(dst_buf);
        return MF_E_TRANSFORM_NEED_MORE_INPUT;
    }
    if (ntstatus == STATUS_BUFFER_TOO_SMALL)
    {
        IMFMediaBuffer_Release(dst_buf);
        return MF_E_BUFFERTOOSMALL;
    }
    if (ntstatus)
    {
        IMFMediaBuffer_Release(dst_buf);
        return E_FAIL;
    }

    IMFMediaBuffer_SetCurrentLength(dst_buf, out_size);
    IMFMediaBuffer_Release(dst_buf);

    if (impl->output_format && impl->output_format->nBlockAlign && impl->output_format->nSamplesPerSec)
    {
        UINT64 out_frames = out_size / impl->output_format->nBlockAlign;
        LONGLONG duration = (LONGLONG)(out_frames * 10000000ULL / impl->output_format->nSamplesPerSec);
        IMFSample_SetSampleDuration(samples->pSample, duration);
        if (impl->has_timestamp)
        {
            IMFSample_SetSampleTime(samples->pSample, impl->next_timestamp);
            impl->next_timestamp += duration;
        }
    }

    if (remaining > 0)
        samples->dwStatus |= MFT_OUTPUT_DATA_BUFFER_INCOMPLETE;

    return S_OK;
}

static HRESULT WINAPI transform_ProcessOutput(IMFTransform *iface, DWORD flags, DWORD count,
        MFT_OUTPUT_DATA_BUFFER *samples, DWORD *status)
{
    struct resampler *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, flags %#lx, count %lu, samples %p, status %p.\n", iface, flags, count, samples, status);

    EnterCriticalSection(&impl->cs);
    hr = transform_ProcessOutput_locked(impl, flags, count, samples, status);
    LeaveCriticalSection(&impl->cs);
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

static inline struct resampler *impl_from_IMediaObject(IMediaObject *iface)
{
    return CONTAINING_RECORD(iface, struct resampler, IMediaObject_iface);
}

static HRESULT WINAPI media_object_QueryInterface(IMediaObject *iface, REFIID iid, void **obj)
{
    return IUnknown_QueryInterface(impl_from_IMediaObject(iface)->outer, iid, obj);
}

static ULONG WINAPI media_object_AddRef(IMediaObject *iface)
{
    return IUnknown_AddRef(impl_from_IMediaObject(iface)->outer);
}

static ULONG WINAPI media_object_Release(IMediaObject *iface)
{
    return IUnknown_Release(impl_from_IMediaObject(iface)->outer);
}

static HRESULT WINAPI media_object_GetStreamCount(IMediaObject *iface, DWORD *input, DWORD *output)
{
    if (!input || !output) return E_POINTER;
    *input = *output = 1;
    return S_OK;
}

static HRESULT WINAPI media_object_GetInputStreamInfo(IMediaObject *iface, DWORD index, DWORD *flags)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (!flags) return E_POINTER;
    *flags = 0;
    return S_OK;
}

static HRESULT WINAPI media_object_GetOutputStreamInfo(IMediaObject *iface, DWORD index, DWORD *flags)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (!flags) return E_POINTER;
    *flags = 0;
    return S_OK;
}

static HRESULT WINAPI media_object_GetInputType(IMediaObject *iface, DWORD index, DWORD type_index,
        DMO_MEDIA_TYPE *type)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (type_index >= ARRAY_SIZE(audio_formats)) return DMO_E_NO_MORE_ITEMS;
    if (type)
    {
        memset(type, 0, sizeof(*type));
        type->majortype = MEDIATYPE_Audio;
        type->subtype = *audio_formats[type_index];
    }
    return S_OK;
}

static HRESULT WINAPI media_object_GetOutputType(IMediaObject *iface, DWORD index, DWORD type_index,
        DMO_MEDIA_TYPE *type)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (type_index >= ARRAY_SIZE(audio_formats)) return DMO_E_NO_MORE_ITEMS;
    if (type)
    {
        memset(type, 0, sizeof(*type));
        type->majortype = MEDIATYPE_Audio;
        type->subtype = *audio_formats[type_index];
    }
    return S_OK;
}

static HRESULT dmo_set_audio_type(struct resampler *impl, BOOL is_output,
        const DMO_MEDIA_TYPE *type, DWORD flags)
{
    IMFMediaType *mf_type = NULL;
    DWORD mft_flags = (flags & DMO_SET_TYPEF_TEST_ONLY) ? MFT_SET_TYPE_TEST_ONLY : 0;
    HRESULT hr;

    if (flags & DMO_SET_TYPEF_CLEAR)
        return is_output ? transform_SetOutputType(&impl->IMFTransform_iface, 0, NULL, 0)
                         : transform_SetInputType(&impl->IMFTransform_iface, 0, NULL, 0);

    if (!type) return E_POINTER;
    if (FAILED(hr = MFCreateMediaType(&mf_type))) return hr;
    if (FAILED(hr = MFInitMediaTypeFromAMMediaType(mf_type, (const AM_MEDIA_TYPE *)type)))
    {
        IMFMediaType_Release(mf_type);
        return DMO_E_TYPE_NOT_ACCEPTED;
    }

    hr = is_output ? transform_SetOutputType(&impl->IMFTransform_iface, 0, mf_type, mft_flags)
                   : transform_SetInputType(&impl->IMFTransform_iface, 0, mf_type, mft_flags);
    IMFMediaType_Release(mf_type);
    return SUCCEEDED(hr) ? S_OK : DMO_E_TYPE_NOT_ACCEPTED;
}

static HRESULT WINAPI media_object_SetInputType(IMediaObject *iface, DWORD index,
        const DMO_MEDIA_TYPE *type, DWORD flags)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    return dmo_set_audio_type(impl_from_IMediaObject(iface), FALSE, type, flags);
}

static HRESULT WINAPI media_object_SetOutputType(IMediaObject *iface, DWORD index,
        const DMO_MEDIA_TYPE *type, DWORD flags)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    return dmo_set_audio_type(impl_from_IMediaObject(iface), TRUE, type, flags);
}

static HRESULT media_object_GetInputCurrentType_locked(struct resampler *impl, DWORD index, DMO_MEDIA_TYPE *type)
{
    IMFMediaType *mf_type;
    AM_MEDIA_TYPE *am_type;
    HRESULT hr;

    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (!type) return E_POINTER;
    if (!impl->input_format) return DMO_E_TYPE_NOT_SET;
    if (FAILED(hr = MFCreateAudioMediaType(impl->input_format, (IMFAudioMediaType **)&mf_type)))
        return hr;
    hr = MFCreateAMMediaTypeFromMFMediaType(mf_type, FORMAT_WaveFormatEx, &am_type);
    IMFMediaType_Release(mf_type);
    if (FAILED(hr)) return hr;
    *type = *(DMO_MEDIA_TYPE *)am_type;
    CoTaskMemFree(am_type);
    return S_OK;
}

static HRESULT WINAPI media_object_GetInputCurrentType(IMediaObject *iface, DWORD index, DMO_MEDIA_TYPE *type)
{
    struct resampler *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_GetInputCurrentType_locked(impl, index, type);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT media_object_GetOutputCurrentType_locked(struct resampler *impl, DWORD index, DMO_MEDIA_TYPE *type)
{
    IMFMediaType *mf_type;
    AM_MEDIA_TYPE *am_type;
    HRESULT hr;

    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (!type) return E_POINTER;
    if (!impl->output_format) return DMO_E_TYPE_NOT_SET;
    if (FAILED(hr = MFCreateAudioMediaType(impl->output_format, (IMFAudioMediaType **)&mf_type)))
        return hr;
    hr = MFCreateAMMediaTypeFromMFMediaType(mf_type, FORMAT_WaveFormatEx, &am_type);
    IMFMediaType_Release(mf_type);
    if (FAILED(hr)) return hr;
    *type = *(DMO_MEDIA_TYPE *)am_type;
    CoTaskMemFree(am_type);
    return S_OK;
}

static HRESULT WINAPI media_object_GetOutputCurrentType(IMediaObject *iface, DWORD index, DMO_MEDIA_TYPE *type)
{
    struct resampler *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_GetOutputCurrentType_locked(impl, index, type);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT media_object_GetInputSizeInfo_locked(struct resampler *impl, DWORD index, DWORD *size,
        DWORD *lookahead, DWORD *alignment)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (!impl->input_format || !impl->output_format) return DMO_E_TYPE_NOT_SET;
    if (size) *size = impl->input_info.cbSize;
    if (lookahead) *lookahead = 0;
    if (alignment) *alignment = 1;
    return S_OK;
}

static HRESULT WINAPI media_object_GetInputSizeInfo(IMediaObject *iface, DWORD index, DWORD *size,
        DWORD *lookahead, DWORD *alignment)
{
    struct resampler *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_GetInputSizeInfo_locked(impl, index, size, lookahead, alignment);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT media_object_GetOutputSizeInfo_locked(struct resampler *impl, DWORD index, DWORD *size,
        DWORD *alignment)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (!impl->input_format || !impl->output_format) return DMO_E_TYPE_NOT_SET;
    if (size) *size = impl->output_info.cbSize;
    if (alignment) *alignment = 1;
    return S_OK;
}

static HRESULT WINAPI media_object_GetOutputSizeInfo(IMediaObject *iface, DWORD index, DWORD *size, DWORD *alignment)
{
    struct resampler *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_GetOutputSizeInfo_locked(impl, index, size, alignment);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT WINAPI media_object_GetInputMaxLatency(IMediaObject *iface, DWORD index, REFERENCE_TIME *latency)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI media_object_SetInputMaxLatency(IMediaObject *iface, DWORD index, REFERENCE_TIME latency)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI media_object_Flush(IMediaObject *iface)
{
    struct resampler *impl = impl_from_IMediaObject(iface);

    EnterCriticalSection(&impl->cs);
    if (impl->resampler.handle)
        winedmo_audio_resampler_flush(impl->resampler);
    impl->has_timestamp = FALSE;
    impl->next_timestamp = 0;
    LeaveCriticalSection(&impl->cs);
    return S_OK;
}

static HRESULT media_object_Discontinuity_locked(struct resampler *impl, DWORD index)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (impl->resampler.handle)
        winedmo_audio_resampler_drain(impl->resampler);
    return S_OK;
}

static HRESULT WINAPI media_object_Discontinuity(IMediaObject *iface, DWORD index)
{
    struct resampler *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_Discontinuity_locked(impl, index);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT WINAPI media_object_AllocateStreamingResources(IMediaObject *iface)
{
    return S_OK;
}

static HRESULT WINAPI media_object_FreeStreamingResources(IMediaObject *iface)
{
    return S_OK;
}

static HRESULT media_object_GetInputStatus_locked(struct resampler *impl, DWORD index, DWORD *flags)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (!flags) return E_POINTER;
    if (!impl->input_format || !impl->output_format) return DMO_E_TYPE_NOT_SET;
    *flags = DMO_INPUT_STATUSF_ACCEPT_DATA;
    return S_OK;
}

static HRESULT WINAPI media_object_GetInputStatus(IMediaObject *iface, DWORD index, DWORD *flags)
{
    struct resampler *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_GetInputStatus_locked(impl, index, flags);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT media_object_ProcessInput_locked(struct resampler *impl, DWORD index,
        IMediaBuffer *buffer, DWORD flags, REFERENCE_TIME timestamp, REFERENCE_TIME timelength)
{
    BYTE *data = NULL;
    DWORD len = 0;
    NTSTATUS status;
    HRESULT hr;

    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (!impl->resampler.handle) return DMO_E_TYPE_NOT_SET;
    if (!buffer) return E_POINTER;

    if (!impl->has_timestamp && (flags & DMO_INPUT_DATA_BUFFERF_TIME))
    {
        impl->has_timestamp = TRUE;
        impl->next_timestamp = timestamp;
    }

    if (FAILED(hr = IMediaBuffer_GetBufferAndLength(buffer, &data, &len)))
        return hr;

    status = winedmo_audio_resampler_push(impl->resampler, data, len);
    return status ? E_FAIL : S_OK;
}

static HRESULT WINAPI media_object_ProcessInput(IMediaObject *iface, DWORD index,
        IMediaBuffer *buffer, DWORD flags, REFERENCE_TIME timestamp, REFERENCE_TIME timelength)
{
    struct resampler *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_ProcessInput_locked(impl, index, buffer, flags, timestamp, timelength);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT media_object_ProcessOutput_locked(struct resampler *impl, DWORD flags, DWORD count,
        DMO_OUTPUT_DATA_BUFFER *buffers, DWORD *status)
{
    BYTE *dst_data = NULL;
    DWORD dst_max = 0;
    UINT32 out_size = 0, remaining = 0;
    NTSTATUS ntstatus;
    HRESULT hr;

    if (count != 1 || !buffers) return E_INVALIDARG;
    if (status) *status = 0;
    buffers[0].dwStatus = 0;

    if (!impl->resampler.handle) return DMO_E_TYPE_NOT_SET;
    if (!buffers[0].pBuffer) return S_FALSE;

    if (FAILED(hr = IMediaBuffer_GetBufferAndLength(buffers[0].pBuffer, &dst_data, NULL)) ||
        FAILED(hr = IMediaBuffer_GetMaxLength(buffers[0].pBuffer, &dst_max)))
        return hr;

    ntstatus = winedmo_audio_resampler_pull(impl->resampler, dst_data, dst_max, &out_size, &remaining);
    if (ntstatus == STATUS_NO_MORE_ENTRIES)
    {
        IMediaBuffer_SetLength(buffers[0].pBuffer, 0);
        return S_FALSE;
    }
    if (ntstatus)
        return E_FAIL;

    IMediaBuffer_SetLength(buffers[0].pBuffer, out_size);
    if (impl->output_format && impl->output_format->nBlockAlign && impl->output_format->nSamplesPerSec)
    {
        UINT64 out_frames = out_size / impl->output_format->nBlockAlign;
        LONGLONG duration = (LONGLONG)(out_frames * 10000000ULL / impl->output_format->nSamplesPerSec);
        buffers[0].rtTimelength = duration;
        buffers[0].dwStatus |= DMO_OUTPUT_DATA_BUFFERF_TIMELENGTH;
        if (impl->has_timestamp)
        {
            buffers[0].rtTimestamp = impl->next_timestamp;
            buffers[0].dwStatus |= DMO_OUTPUT_DATA_BUFFERF_TIME;
            impl->next_timestamp += duration;
        }
    }
    if (remaining > 0)
        buffers[0].dwStatus |= DMO_OUTPUT_DATA_BUFFERF_INCOMPLETE;

    return S_OK;
}

static HRESULT WINAPI media_object_ProcessOutput(IMediaObject *iface, DWORD flags, DWORD count,
        DMO_OUTPUT_DATA_BUFFER *buffers, DWORD *status)
{
    struct resampler *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_ProcessOutput_locked(impl, flags, count, buffers, status);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT WINAPI media_object_Lock(IMediaObject *iface, LONG lock)
{
    struct resampler *impl = impl_from_IMediaObject(iface);

    if (lock)
        EnterCriticalSection(&impl->cs);
    else
        LeaveCriticalSection(&impl->cs);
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

static inline struct resampler *impl_from_IPropertyBag(IPropertyBag *iface)
{
    return CONTAINING_RECORD(iface, struct resampler, IPropertyBag_iface);
}

static HRESULT WINAPI property_bag_QueryInterface(IPropertyBag *iface, REFIID iid, void **out)
{
    return IUnknown_QueryInterface(impl_from_IPropertyBag(iface)->outer, iid, out);
}

static ULONG WINAPI property_bag_AddRef(IPropertyBag *iface)
{
    return IUnknown_AddRef(impl_from_IPropertyBag(iface)->outer);
}

static ULONG WINAPI property_bag_Release(IPropertyBag *iface)
{
    return IUnknown_Release(impl_from_IPropertyBag(iface)->outer);
}

static HRESULT WINAPI property_bag_Read(IPropertyBag *iface, const WCHAR *prop_name, VARIANT *value,
        IErrorLog *error_log)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI property_bag_Write(IPropertyBag *iface, const WCHAR *prop_name, VARIANT *value)
{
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

static inline struct resampler *impl_from_IPropertyStore(IPropertyStore *iface)
{
    return CONTAINING_RECORD(iface, struct resampler, IPropertyStore_iface);
}

static HRESULT WINAPI property_store_QueryInterface(IPropertyStore *iface, REFIID iid, void **out)
{
    return IUnknown_QueryInterface(impl_from_IPropertyStore(iface)->outer, iid, out);
}

static ULONG WINAPI property_store_AddRef(IPropertyStore *iface)
{
    return IUnknown_AddRef(impl_from_IPropertyStore(iface)->outer);
}

static ULONG WINAPI property_store_Release(IPropertyStore *iface)
{
    return IUnknown_Release(impl_from_IPropertyStore(iface)->outer);
}

static HRESULT WINAPI property_store_GetCount(IPropertyStore *iface, DWORD *count)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI property_store_GetAt(IPropertyStore *iface, DWORD index, PROPERTYKEY *key)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI property_store_GetValue(IPropertyStore *iface, REFPROPERTYKEY key, PROPVARIANT *value)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI property_store_SetValue(IPropertyStore *iface, REFPROPERTYKEY key, REFPROPVARIANT value)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI property_store_Commit(IPropertyStore *iface)
{
    return E_NOTIMPL;
}

static const IPropertyStoreVtbl property_store_vtbl =
{
    property_store_QueryInterface,
    property_store_AddRef,
    property_store_Release,
    property_store_GetCount,
    property_store_GetAt,
    property_store_GetValue,
    property_store_SetValue,
    property_store_Commit,
};

static inline struct resampler *impl_from_IWMResamplerProps(IWMResamplerProps *iface)
{
    return CONTAINING_RECORD(iface, struct resampler, IWMResamplerProps_iface);
}

static HRESULT WINAPI resampler_props_QueryInterface(IWMResamplerProps *iface, REFIID iid, void **out)
{
    return IUnknown_QueryInterface(impl_from_IWMResamplerProps(iface)->outer, iid, out);
}

static ULONG WINAPI resampler_props_AddRef(IWMResamplerProps *iface)
{
    return IUnknown_AddRef(impl_from_IWMResamplerProps(iface)->outer);
}

static ULONG WINAPI resampler_props_Release(IWMResamplerProps *iface)
{
    return IUnknown_Release(impl_from_IWMResamplerProps(iface)->outer);
}

static HRESULT WINAPI resampler_props_SetHalfFilterLength(IWMResamplerProps *iface, LONG length)
{
    return S_OK;
}

static HRESULT WINAPI resampler_props_SetUserChannelMtx(IWMResamplerProps *iface, ChMtxType *conversion_matrix)
{
    FIXME("iface %p, userChannelMtx %p stub!\n", iface, conversion_matrix);
    return E_NOTIMPL;
}

static const IWMResamplerPropsVtbl resampler_props_vtbl =
{
    resampler_props_QueryInterface,
    resampler_props_AddRef,
    resampler_props_Release,
    resampler_props_SetHalfFilterLength,
    resampler_props_SetUserChannelMtx,
};

static HRESULT WINAPI resampler_factory_CreateInstance(IClassFactory *iface, IUnknown *outer,
        REFIID riid, void **out)
{
    struct resampler *impl;
    HRESULT hr;

    TRACE("outer %p, riid %s, out %p.\n", outer, debugstr_guid(riid), out);

    if (outer && !IsEqualGUID(riid, &IID_IUnknown))
        return CLASS_E_NOAGGREGATION;

    if (!(impl = calloc(1, sizeof(*impl))))
        return E_OUTOFMEMORY;

    impl->IUnknown_inner.lpVtbl = &unknown_vtbl;
    impl->IMFTransform_iface.lpVtbl = &transform_vtbl;
    impl->IMediaObject_iface.lpVtbl = &media_object_vtbl;
    impl->IPropertyBag_iface.lpVtbl = &property_bag_vtbl;
    impl->IPropertyStore_iface.lpVtbl = &property_store_vtbl;
    impl->IWMResamplerProps_iface.lpVtbl = &resampler_props_vtbl;
    impl->refcount = 1;
    impl->outer = outer ? outer : &impl->IUnknown_inner;
    InitializeCriticalSection(&impl->cs);
    impl->input_info.cbAlignment = 1;
    impl->output_info.cbAlignment = 1;

    if (outer)
    {
        *out = &impl->IUnknown_inner;
        return S_OK;
    }

    hr = IUnknown_QueryInterface(&impl->IUnknown_inner, riid, out);
    IUnknown_Release(&impl->IUnknown_inner);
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

static const IClassFactoryVtbl resampler_factory_vtbl =
{
    class_factory_QueryInterface,
    class_factory_AddRef,
    class_factory_Release,
    resampler_factory_CreateInstance,
    class_factory_LockServer,
};

static IClassFactory resampler_factory = {&resampler_factory_vtbl};

/***********************************************************************
 *              DllGetClassObject (resampledmo.@)
 */
HRESULT WINAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void **out)
{
    if (IsEqualGUID(clsid, &CLSID_CResamplerMediaObject))
        return IClassFactory_QueryInterface(&resampler_factory, riid, out);

    *out = NULL;
    FIXME("Unknown clsid %s.\n", debugstr_guid(clsid));
    return CLASS_E_CLASSNOTAVAILABLE;
}

/***********************************************************************
 *              DllRegisterServer (resampledmo.@)
 */
HRESULT WINAPI DllRegisterServer(void)
{
    MFT_REGISTER_TYPE_INFO resampler_mft_types[] =
    {
        {MFMediaType_Audio, MFAudioFormat_PCM},
        {MFMediaType_Audio, MFAudioFormat_Float},
    };
    DMO_PARTIAL_MEDIATYPE resampler_dmo_types[] =
    {
        {.type = MEDIATYPE_Audio, .subtype = MEDIASUBTYPE_PCM},
        {.type = MEDIATYPE_Audio, .subtype = MEDIASUBTYPE_IEEE_FLOAT},
    };
    HRESULT hr;

    TRACE("\n");

    if (FAILED(hr = __wine_register_resources()))
        return hr;
    if (FAILED(hr = MFTRegister(CLSID_CResamplerMediaObject, MFT_CATEGORY_AUDIO_EFFECT,
            (WCHAR *)L"Resampler MFT", MFT_ENUM_FLAG_SYNCMFT,
            ARRAY_SIZE(resampler_mft_types), resampler_mft_types,
            ARRAY_SIZE(resampler_mft_types), resampler_mft_types, NULL)))
        return hr;
    if (FAILED(hr = DMORegister(L"Resampler DMO", &CLSID_CResamplerMediaObject, &DMOCATEGORY_AUDIO_EFFECT, 0,
            ARRAY_SIZE(resampler_dmo_types), resampler_dmo_types,
            ARRAY_SIZE(resampler_dmo_types), resampler_dmo_types)))
        return hr;

    return S_OK;
}

/***********************************************************************
 *              DllUnregisterServer (resampledmo.@)
 */
HRESULT WINAPI DllUnregisterServer(void)
{
    HRESULT hr;

    TRACE("\n");

    if (FAILED(hr = __wine_unregister_resources()))
        return hr;
    if (FAILED(hr = MFTUnregister(CLSID_CResamplerMediaObject)))
        return hr;
    if (FAILED(hr = DMOUnregister(&CLSID_CResamplerMediaObject, &DMOCATEGORY_AUDIO_EFFECT)))
        return hr;

    return S_OK;
}
