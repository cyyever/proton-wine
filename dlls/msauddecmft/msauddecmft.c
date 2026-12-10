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

#include "ks.h"
#include "ksmedia.h"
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
WINE_DECLARE_DEBUG_CHANNEL(winediag);

#include "initguid.h"

DEFINE_MEDIATYPE_GUID(MFAudioFormat_RAW_AAC, WAVE_FORMAT_RAW_AAC1);
static const GUID CLSID_WineAudioDecoder = {0x480b1517,0xc8e9,0x4eaf,{0xb0,0x06,0xe6,0x30,0x07,0x18,0xd8,0x5d}};

#define NEXT_WAVEFORMATEXTENSIBLE(format) (WAVEFORMATEXTENSIBLE *)((BYTE *)(&(format)->Format + 1) + (format)->Format.cbSize)

static const WAVEFORMATEXTENSIBLE audio_decoder_output_types[] =
{
    {.Format = {.wFormatTag = WAVE_FORMAT_IEEE_FLOAT, .wBitsPerSample = 32, .nSamplesPerSec = 48000, .nChannels = 2,
                .cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)}},
    {.Format = {.wFormatTag = WAVE_FORMAT_PCM, .wBitsPerSample = 16, .nSamplesPerSec = 48000, .nChannels = 2,
                .cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)}},
};

static const UINT32 default_channel_mask[] =
{
    0,
    SPEAKER_FRONT_CENTER,
    KSAUDIO_SPEAKER_STEREO,
    SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_BACK_CENTER,
    KSAUDIO_SPEAKER_QUAD,
    KSAUDIO_SPEAKER_QUAD | SPEAKER_FRONT_CENTER,
    KSAUDIO_SPEAKER_5POINT1,
    KSAUDIO_SPEAKER_5POINT1 | SPEAKER_BACK_CENTER,
    KSAUDIO_SPEAKER_7POINT1_SURROUND,
};

struct audio_decoder
{
    IMFTransform IMFTransform_iface;
    LONG refcount;
    CRITICAL_SECTION cs;

    UINT input_type_count;
    const WAVEFORMATEXTENSIBLE *input_types;

    IMFMediaType *input_type;
    IMFMediaType *output_type;

    struct winedmo_decoder decoder;
};

static struct audio_decoder *impl_from_IMFTransform(IMFTransform *iface)
{
    return CONTAINING_RECORD(iface, struct audio_decoder, IMFTransform_iface);
}

static BOOL matches_format(const WAVEFORMATEXTENSIBLE *a, const WAVEFORMATEXTENSIBLE *b)
{
    if (a->Format.wFormatTag == WAVE_FORMAT_EXTENSIBLE && b->Format.wFormatTag == WAVE_FORMAT_EXTENSIBLE)
        return IsEqualGUID(&a->SubFormat, &b->SubFormat);
    if (a->Format.wFormatTag == WAVE_FORMAT_EXTENSIBLE)
        return a->SubFormat.Data1 == b->Format.wFormatTag;
    if (b->Format.wFormatTag == WAVE_FORMAT_EXTENSIBLE)
        return b->SubFormat.Data1 == a->Format.wFormatTag;
    return a->Format.wFormatTag == b->Format.wFormatTag;
}

static HRESULT try_create_winedmo_decoder(struct audio_decoder *impl)
{
    struct winedmo_audio_decoder_config cfg = {0};
    BYTE *user_data = NULL;
    UINT32 user_data_size = 0;
    const BYTE *extradata = NULL;
    UINT32 extradata_size = 0;
    GUID out_subtype;
    NTSTATUS status;
    HRESULT hr;

    winedmo_audio_decoder_destroy(&impl->decoder);

    if (FAILED(hr = IMFMediaType_GetGUID(impl->input_type, &MF_MT_SUBTYPE, &cfg.subtype)))
        return hr;

    IMFMediaType_GetUINT32(impl->input_type, &MF_MT_AUDIO_NUM_CHANNELS, &cfg.channels);
    IMFMediaType_GetUINT32(impl->input_type, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &cfg.sample_rate);
    IMFMediaType_GetUINT32(impl->input_type, &MF_MT_AUDIO_BITS_PER_SAMPLE, &cfg.bits_per_sample);
    IMFMediaType_GetUINT32(impl->input_type, &MF_MT_AUDIO_BLOCK_ALIGNMENT, &cfg.block_align);
    IMFMediaType_GetUINT32(impl->input_type, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, &cfg.avg_bytes_per_sec);
    IMFMediaType_GetUINT32(impl->input_type, &MF_MT_AUDIO_CHANNEL_MASK, &cfg.channel_mask);

    if (SUCCEEDED(IMFMediaType_GetBlobSize(impl->input_type, &MF_MT_USER_DATA, &user_data_size)) && user_data_size)
    {
        if (!(user_data = malloc(user_data_size)))
            return E_OUTOFMEMORY;
        if (FAILED(hr = IMFMediaType_GetBlob(impl->input_type, &MF_MT_USER_DATA, user_data, user_data_size, &user_data_size)))
        {
            free(user_data);
            return hr;
        }
    }

    if (FAILED(IMFMediaType_GetUINT32(impl->input_type, &MF_MT_AAC_PAYLOAD_TYPE, &cfg.payload_type)))
    {
        if (IsEqualGUID(&cfg.subtype, &MFAudioFormat_AAC) && user_data && user_data_size >= 2)
            cfg.payload_type = *(const UINT16 *)user_data;
        else
            cfg.payload_type = 0;
    }

    if (IsEqualGUID(&cfg.subtype, &MFAudioFormat_AAC))
    {
        /* HEAACWAVEINFO prefixes MF_MT_USER_DATA with 12 bytes before AudioSpecificConfig. */
        if (user_data && user_data_size > 12)
        {
            extradata = user_data + 12;
            extradata_size = user_data_size - 12;
        }
    }
    else if (user_data && user_data_size)
    {
        /* MFAudioFormat_RAW_AAC, MFAudioFormat_ADTS, Vorbis, Opus use 0-byte offset. */
        extradata = user_data;
        extradata_size = user_data_size;
    }

    if (FAILED(hr = IMFMediaType_GetGUID(impl->output_type, &MF_MT_SUBTYPE, &out_subtype)))
    {
        free(user_data);
        return hr;
    }

    if (IsEqualGUID(&out_subtype, &MFAudioFormat_Float))
        cfg.output.format_tag = WAVE_FORMAT_IEEE_FLOAT;
    else if (IsEqualGUID(&out_subtype, &MFAudioFormat_PCM))
        cfg.output.format_tag = WAVE_FORMAT_PCM;
    else
    {
        free(user_data);
        return MF_E_INVALIDMEDIATYPE;
    }

    IMFMediaType_GetUINT32(impl->output_type, &MF_MT_AUDIO_NUM_CHANNELS, &cfg.output.channels);
    IMFMediaType_GetUINT32(impl->output_type, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &cfg.output.sample_rate);
    IMFMediaType_GetUINT32(impl->output_type, &MF_MT_AUDIO_BITS_PER_SAMPLE, &cfg.output.bits_per_sample);
    IMFMediaType_GetUINT32(impl->output_type, &MF_MT_AUDIO_CHANNEL_MASK, &cfg.output.channel_mask);

    if (!cfg.output.bits_per_sample)
        cfg.output.bits_per_sample = (cfg.output.format_tag == WAVE_FORMAT_IEEE_FLOAT) ? 32 : 16;

    status = winedmo_audio_decoder_create(&cfg, extradata, extradata_size, &impl->decoder);
    free(user_data);

    if (status)
    {
        WARN("winedmo_audio_decoder_create failed, status %#lx.\n", status);
        return MF_E_INVALIDMEDIATYPE;
    }

    return S_OK;
}

static HRESULT WINAPI transform_QueryInterface(IMFTransform *iface, REFIID iid, void **out)
{
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);

    TRACE("iface %p, iid %s, out %p.\n", iface, debugstr_guid(iid), out);

    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IMFTransform))
        *out = &decoder->IMFTransform_iface;
    else
    {
        *out = NULL;
        WARN("%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid(iid));
        return E_NOINTERFACE;
    }

    IUnknown_AddRef((IUnknown *)*out);
    return S_OK;
}

static ULONG WINAPI transform_AddRef(IMFTransform *iface)
{
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
    ULONG refcount = InterlockedIncrement(&decoder->refcount);
    TRACE("iface %p increasing refcount to %lu.\n", decoder, refcount);
    return refcount;
}

static ULONG WINAPI transform_Release(IMFTransform *iface)
{
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
    ULONG refcount = InterlockedDecrement(&decoder->refcount);

    TRACE("iface %p decreasing refcount to %lu.\n", decoder, refcount);

    if (!refcount)
    {
        winedmo_audio_decoder_destroy(&decoder->decoder);
        if (decoder->input_type)
            IMFMediaType_Release(decoder->input_type);
        if (decoder->output_type)
            IMFMediaType_Release(decoder->output_type);
        DeleteCriticalSection(&decoder->cs);
        free(decoder);
    }

    return refcount;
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

static HRESULT WINAPI transform_GetInputStreamInfo(IMFTransform *iface, DWORD id, MFT_INPUT_STREAM_INFO *info)
{
    TRACE("iface %p, id %#lx, info %p.\n", iface, id, info);

    if (id)
        return MF_E_INVALIDSTREAMNUMBER;

    memset(info, 0, sizeof(*info));
    info->dwFlags = MFT_INPUT_STREAM_WHOLE_SAMPLES | MFT_INPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER
            | MFT_INPUT_STREAM_FIXED_SAMPLE_SIZE | MFT_INPUT_STREAM_HOLDS_BUFFERS;

    return S_OK;
}

static HRESULT WINAPI transform_GetOutputStreamInfo(IMFTransform *iface, DWORD id, MFT_OUTPUT_STREAM_INFO *info)
{
    TRACE("iface %p, id %#lx, info %p.\n", iface, id, info);

    if (id)
        return MF_E_INVALIDSTREAMNUMBER;

    memset(info, 0, sizeof(*info));
    info->dwFlags = MFT_OUTPUT_STREAM_WHOLE_SAMPLES;
    info->cbSize = 0xc000;

    return S_OK;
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
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
    const WAVEFORMATEXTENSIBLE *format = decoder->input_types;
    UINT count = decoder->input_type_count;

    TRACE("iface %p, id %#lx, index %#lx, type %p.\n", iface, id, index, type);

    *type = NULL;
    if (id)
        return MF_E_INVALIDSTREAMNUMBER;
    for (format = decoder->input_types; index > 0 && count > 0; index--, count--)
        format = NEXT_WAVEFORMATEXTENSIBLE(format);
    return count ? MFCreateAudioMediaType(&format->Format, (IMFAudioMediaType **)type) : MF_E_NO_MORE_TYPES;
}

static HRESULT transform_GetOutputAvailableType_locked(struct audio_decoder *decoder, DWORD id, DWORD index,
        IMFMediaType **type)
{
    UINT32 channel_count, sample_rate;
    WAVEFORMATEXTENSIBLE wfx = {{0}};
    IMFMediaType *media_type;
    HRESULT hr;

    *type = NULL;

    if (id)
        return MF_E_INVALIDSTREAMNUMBER;
    if (!decoder->input_type)
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    wfx = audio_decoder_output_types[index % ARRAY_SIZE(audio_decoder_output_types)];

    if (FAILED(IMFMediaType_GetUINT32(decoder->input_type, &MF_MT_AUDIO_NUM_CHANNELS, &channel_count))
            || !channel_count)
        channel_count = wfx.Format.nChannels;
    if (FAILED(IMFMediaType_GetUINT32(decoder->input_type, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &sample_rate))
            || !sample_rate)
        sample_rate = wfx.Format.nSamplesPerSec;

    if (channel_count >= ARRAY_SIZE(default_channel_mask))
        return MF_E_INVALIDMEDIATYPE;

    if (channel_count > 2 && index >= ARRAY_SIZE(audio_decoder_output_types))
    {
        /* If there are more than two channels in the input type, additionally list 2-channel downmix types. */
        index -= ARRAY_SIZE(audio_decoder_output_types);
        channel_count = 2;
    }

    if (index >= ARRAY_SIZE(audio_decoder_output_types))
        return MF_E_NO_MORE_TYPES;

    wfx.Format.nChannels = channel_count;
    wfx.Format.nSamplesPerSec = sample_rate;
    wfx.Format.nBlockAlign = wfx.Format.wBitsPerSample * wfx.Format.nChannels / 8;
    wfx.Format.nAvgBytesPerSec = wfx.Format.nSamplesPerSec * wfx.Format.nBlockAlign;

    if (wfx.Format.nChannels >= 3)
    {
        wfx.SubFormat = MFAudioFormat_Base;
        wfx.SubFormat.Data1 = wfx.Format.wFormatTag;
        wfx.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        wfx.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        wfx.dwChannelMask = default_channel_mask[wfx.Format.nChannels];
    }
    else
    {
        wfx.Format.cbSize = 0;
    }

    if (FAILED(hr = MFCreateAudioMediaType(&wfx.Format, (IMFAudioMediaType **)&media_type)))
        return hr;
    if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_FIXED_SIZE_SAMPLES, 1)))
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
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, index %#lx, type %p.\n", iface, id, index, type);

    EnterCriticalSection(&decoder->cs);
    hr = transform_GetOutputAvailableType_locked(decoder, id, index, type);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_SetInputType_locked(struct audio_decoder *decoder, DWORD id, IMFMediaType *type, DWORD flags)
{
    UINT32 size, count = decoder->input_type_count;
    const WAVEFORMATEXTENSIBLE *format;
    WAVEFORMATEXTENSIBLE *wfx_alloc, wfx;
    GUID subtype = {0};
    UINT32 payload_type = 0, user_data_size = 0;
    HRESULT hr;

    if (id)
        return MF_E_INVALIDSTREAMNUMBER;

    if (!type)
    {
        if (decoder->input_type)
        {
            IMFMediaType_Release(decoder->input_type);
            decoder->input_type = NULL;
        }
        if (decoder->output_type)
        {
            IMFMediaType_Release(decoder->output_type);
            decoder->output_type = NULL;
        }
        winedmo_audio_decoder_destroy(&decoder->decoder);
        return S_OK;
    }

    if (FAILED(hr = MFCreateWaveFormatExFromMFMediaType(type, (WAVEFORMATEX **)&wfx_alloc, &size,
            MFWaveFormatExConvertFlag_ForceExtensible)))
        return hr;
    wfx = *wfx_alloc;
    CoTaskMemFree(wfx_alloc);

    for (format = decoder->input_types; count > 0 && !matches_format(format, &wfx); count--)
        format = NEXT_WAVEFORMATEXTENSIBLE(format);
    if (!count)
        return MF_E_INVALIDMEDIATYPE;

    if (wfx.Format.nChannels >= ARRAY_SIZE(default_channel_mask) || !wfx.Format.nSamplesPerSec)
        return MF_E_INVALIDMEDIATYPE;

    IMFMediaType_GetGUID(type, &MF_MT_SUBTYPE, &subtype);
    IMFMediaType_GetBlobSize(type, &MF_MT_USER_DATA, &user_data_size);
    if (FAILED(IMFMediaType_GetUINT32(type, &MF_MT_AAC_PAYLOAD_TYPE, &payload_type)))
    {
        BYTE hdr[2];
        if (IsEqualGUID(&subtype, &MFAudioFormat_AAC) && user_data_size >= 2 &&
                SUCCEEDED(IMFMediaType_GetBlob(type, &MF_MT_USER_DATA, hdr, sizeof(hdr), NULL)))
            payload_type = hdr[0] | ((UINT32)hdr[1] << 8);
    }

    /* Raw AAC requires at least 2 bytes of AudioSpecificConfig; ADTS/LOAS are self-describing. */
    if (IsEqualGUID(&subtype, &MFAudioFormat_AAC) && payload_type == 0 && user_data_size < 14)
        return MF_E_INVALIDMEDIATYPE;
    if (IsEqualGUID(&subtype, &MFAudioFormat_RAW_AAC) && user_data_size < 2)
        return MF_E_INVALIDMEDIATYPE;

    if (flags & MFT_SET_TYPE_TEST_ONLY)
        return S_OK;

    if (!decoder->input_type && FAILED(hr = MFCreateMediaType(&decoder->input_type)))
        return hr;

    if (decoder->output_type)
    {
        IMFMediaType_Release(decoder->output_type);
        decoder->output_type = NULL;
    }
    winedmo_audio_decoder_destroy(&decoder->decoder);

    return IMFMediaType_CopyAllItems(type, (IMFAttributes *)decoder->input_type);
}

static HRESULT WINAPI transform_SetInputType(IMFTransform *iface, DWORD id, IMFMediaType *type, DWORD flags)
{
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, type %p, flags %#lx.\n", iface, id, type, flags);

    EnterCriticalSection(&decoder->cs);
    hr = transform_SetInputType_locked(decoder, id, type, flags);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_SetOutputType_locked(struct audio_decoder *decoder, DWORD id, IMFMediaType *type, DWORD flags)
{
    WAVEFORMATEXTENSIBLE *format, wfx;
    UINT32 size;
    HRESULT hr;
    ULONG i;

    if (id)
        return MF_E_INVALIDSTREAMNUMBER;

    if (!type)
    {
        if (decoder->output_type)
        {
            IMFMediaType_Release(decoder->output_type);
            decoder->output_type = NULL;
        }
        winedmo_audio_decoder_destroy(&decoder->decoder);
        return S_OK;
    }

    if (!decoder->input_type)
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    if (FAILED(hr = MFCreateWaveFormatExFromMFMediaType(type, (WAVEFORMATEX **)&format, &size,
            MFWaveFormatExConvertFlag_ForceExtensible)))
        return hr;
    wfx = *format;
    CoTaskMemFree(format);

    for (i = 0; i < ARRAY_SIZE(audio_decoder_output_types); ++i)
        if (matches_format(&audio_decoder_output_types[i], &wfx))
            break;
    if (i == ARRAY_SIZE(audio_decoder_output_types))
        return MF_E_INVALIDMEDIATYPE;

    if (!wfx.Format.wBitsPerSample || !wfx.Format.nChannels || !wfx.Format.nSamplesPerSec)
        return MF_E_INVALIDMEDIATYPE;
    if (flags & MFT_SET_TYPE_TEST_ONLY)
        return S_OK;

    wfx.Format.nBlockAlign = wfx.Format.wBitsPerSample * wfx.Format.nChannels / 8;
    wfx.Format.nAvgBytesPerSec = wfx.Format.nBlockAlign * wfx.Format.nSamplesPerSec;

    if (decoder->output_type)
    {
        IMFMediaType_Release(decoder->output_type);
        decoder->output_type = NULL;
    }
    if (FAILED(hr = MFCreateAudioMediaType(&wfx.Format, (IMFAudioMediaType **)&decoder->output_type)))
        return hr;

    if (FAILED(hr = try_create_winedmo_decoder(decoder)))
        goto failed;

    return S_OK;

failed:
    IMFMediaType_Release(decoder->output_type);
    decoder->output_type = NULL;
    return hr;
}

static HRESULT WINAPI transform_SetOutputType(IMFTransform *iface, DWORD id, IMFMediaType *type, DWORD flags)
{
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, type %p, flags %#lx.\n", iface, id, type, flags);

    EnterCriticalSection(&decoder->cs);
    hr = transform_SetOutputType_locked(decoder, id, type, flags);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_GetInputCurrentType_locked(struct audio_decoder *decoder, DWORD id, IMFMediaType **out)
{
    IMFMediaType *type;
    HRESULT hr;

    if (id)
        return MF_E_INVALIDSTREAMNUMBER;
    if (!decoder->input_type)
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    if (FAILED(hr = MFCreateMediaType(&type)))
        return hr;
    if (SUCCEEDED(hr = IMFMediaType_CopyAllItems(decoder->input_type, (IMFAttributes *)type)))
        IMFMediaType_AddRef(*out = type);
    IMFMediaType_Release(type);

    return hr;
}

static HRESULT WINAPI transform_GetInputCurrentType(IMFTransform *iface, DWORD id, IMFMediaType **out)
{
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, out %p.\n", iface, id, out);

    EnterCriticalSection(&decoder->cs);
    hr = transform_GetInputCurrentType_locked(decoder, id, out);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_GetOutputCurrentType_locked(struct audio_decoder *decoder, DWORD id, IMFMediaType **out)
{
    IMFMediaType *type;
    HRESULT hr;

    if (id)
        return MF_E_INVALIDSTREAMNUMBER;
    if (!decoder->output_type)
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    if (FAILED(hr = MFCreateMediaType(&type)))
        return hr;
    if (SUCCEEDED(hr = IMFMediaType_CopyAllItems(decoder->output_type, (IMFAttributes *)type)))
        IMFMediaType_AddRef(*out = type);
    IMFMediaType_Release(type);

    return hr;
}

static HRESULT WINAPI transform_GetOutputCurrentType(IMFTransform *iface, DWORD id, IMFMediaType **out)
{
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, out %p.\n", iface, id, out);

    EnterCriticalSection(&decoder->cs);
    hr = transform_GetOutputCurrentType_locked(decoder, id, out);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_GetInputStatus_locked(struct audio_decoder *decoder, DWORD id, DWORD *flags)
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
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, flags %p.\n", iface, id, flags);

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
    FIXME("iface %p, id %#lx, event %p stub!\n", iface, id, event);
    return E_NOTIMPL;
}

static HRESULT transform_ProcessMessage_locked(struct audio_decoder *decoder, MFT_MESSAGE_TYPE message,
        ULONG_PTR param)
{
    switch (message)
    {
    case MFT_MESSAGE_COMMAND_DRAIN:
        if (!decoder->decoder.handle) return S_OK;
        return winedmo_audio_decoder_drain(decoder->decoder) ? E_FAIL : S_OK;

    case MFT_MESSAGE_COMMAND_FLUSH:
        if (!decoder->decoder.handle) return S_OK;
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
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, message %#x, param %Ix.\n", iface, message, param);

    EnterCriticalSection(&decoder->cs);
    hr = transform_ProcessMessage_locked(decoder, message, param);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_ProcessInput_locked(struct audio_decoder *decoder, DWORD id, IMFSample *sample, DWORD flags)
{
    struct winedmo_decoder_packet pkt = {0};
    IMFMediaBuffer *buffer = NULL;
    BYTE *data = NULL;
    DWORD cur_len = 0;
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
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, sample %p, flags %#lx.\n", iface, id, sample, flags);

    EnterCriticalSection(&decoder->cs);
    hr = transform_ProcessInput_locked(decoder, id, sample, flags);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_ProcessOutput_locked(struct audio_decoder *decoder, DWORD flags, DWORD count,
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
        return E_INVALIDARG;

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
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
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

static const HEAACWAVEINFO aac_decoder_input_types[] =
{
#define MAKE_HEAACWAVEINFO(format, payload) \
    {.wfx = {.wFormatTag = format, .nChannels = 6, .nSamplesPerSec = 48000, .nAvgBytesPerSec = 1152000, \
             .nBlockAlign = 24, .wBitsPerSample = 32, .cbSize = sizeof(HEAACWAVEINFO) - sizeof(WAVEFORMATEX)}, \
     .wPayloadType = payload}

    MAKE_HEAACWAVEINFO(WAVE_FORMAT_MPEG_HEAAC, 0),
    MAKE_HEAACWAVEINFO(WAVE_FORMAT_RAW_AAC1, 0),
    MAKE_HEAACWAVEINFO(WAVE_FORMAT_MPEG_HEAAC, 1),
    MAKE_HEAACWAVEINFO(WAVE_FORMAT_MPEG_HEAAC, 3),
    MAKE_HEAACWAVEINFO(WAVE_FORMAT_MPEG_ADTS_AAC, 0),

#undef MAKE_HEAACWAVEINFO
};

static const WAVEFORMATEXTENSIBLE audio_decoder_input_types[] =
{
    {.Format = {.wFormatTag = WAVE_FORMAT_EXTENSIBLE, .nChannels = 6, .nSamplesPerSec = 48000, .nAvgBytesPerSec = 1152000,
                .nBlockAlign = 24, .wBitsPerSample = 32, .cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)},
     .SubFormat = {0x8d2fd10b,0x5841,0x4a6b,{0x89,0x05,0x58,0x8f,0xec,0x1a,0xde,0xd9}}},
    {.Format = {.wFormatTag = WAVE_FORMAT_OPUS, .nChannels = 6, .nSamplesPerSec = 48000, .nAvgBytesPerSec = 1152000,
                .nBlockAlign = 24, .wBitsPerSample = 32, .cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)}},
};

static HRESULT create_audio_decoder(const WAVEFORMATEXTENSIBLE *input_types, UINT input_type_count,
        IUnknown *outer, REFIID riid, void **out)
{
    struct audio_decoder *decoder;
    HRESULT hr;

    *out = NULL;
    if (outer)
        return CLASS_E_NOAGGREGATION;

    if (!(decoder = calloc(1, sizeof(*decoder))))
        return E_OUTOFMEMORY;

    decoder->IMFTransform_iface.lpVtbl = &transform_vtbl;
    decoder->refcount = 1;
    InitializeCriticalSection(&decoder->cs);
    decoder->input_types = input_types;
    decoder->input_type_count = input_type_count;

    hr = IMFTransform_QueryInterface(&decoder->IMFTransform_iface, riid, out);
    IMFTransform_Release(&decoder->IMFTransform_iface);
    return hr;
}

static HRESULT WINAPI audio_decoder_factory_CreateInstance(IClassFactory *iface, IUnknown *outer,
        REFIID riid, void **out)
{
    TRACE("iface %p, outer %p, riid %s, out %p.\n", iface, outer, debugstr_guid(riid), out);

    if (winedmo_audio_decoder_check(&MFAudioFormat_Vorbis) &&
        winedmo_audio_decoder_check(&MFAudioFormat_Opus))
    {
        ERR_(winediag)("FFmpeg does not support Vorbis/Opus decoding.\n");
        return E_FAIL;
    }

    return create_audio_decoder(audio_decoder_input_types, ARRAY_SIZE(audio_decoder_input_types),
            outer, riid, out);
}

static HRESULT WINAPI aac_decoder_factory_CreateInstance(IClassFactory *iface, IUnknown *outer,
        REFIID riid, void **out)
{
    TRACE("iface %p, outer %p, riid %s, out %p.\n", iface, outer, debugstr_guid(riid), out);

    if (winedmo_audio_decoder_check(&MFAudioFormat_AAC))
    {
        ERR_(winediag)("FFmpeg does not support AAC decoding.\n");
        return E_FAIL;
    }

    return create_audio_decoder((const WAVEFORMATEXTENSIBLE *)aac_decoder_input_types,
            ARRAY_SIZE(aac_decoder_input_types), outer, riid, out);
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

static const IClassFactoryVtbl aac_decoder_factory_vtbl =
{
    class_factory_QueryInterface,
    class_factory_AddRef,
    class_factory_Release,
    aac_decoder_factory_CreateInstance,
    class_factory_LockServer,
};

static IClassFactory aac_decoder_factory = {&aac_decoder_factory_vtbl};

static const IClassFactoryVtbl audio_decoder_factory_vtbl =
{
    class_factory_QueryInterface,
    class_factory_AddRef,
    class_factory_Release,
    audio_decoder_factory_CreateInstance,
    class_factory_LockServer,
};

static IClassFactory audio_decoder_factory = {&audio_decoder_factory_vtbl};

/***********************************************************************
 *              DllGetClassObject (msauddecmft.@)
 */
HRESULT WINAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void **out)
{
    if (IsEqualGUID(clsid, &CLSID_MSAACDecMFT))
        return IClassFactory_QueryInterface(&aac_decoder_factory, riid, out);
    if (IsEqualGUID(clsid, &CLSID_WineAudioDecoder))
        return IClassFactory_QueryInterface(&audio_decoder_factory, riid, out);

    *out = NULL;
    FIXME("Unknown clsid %s.\n", debugstr_guid(clsid));
    return CLASS_E_CLASSNOTAVAILABLE;
}

/***********************************************************************
 *              DllRegisterServer (msauddecmft.@)
 */
HRESULT WINAPI DllRegisterServer(void)
{
    MFT_REGISTER_TYPE_INFO aac_decoder_mft_inputs[] =
    {
        {MFMediaType_Audio, MFAudioFormat_AAC},
        {MFMediaType_Audio, MFAudioFormat_RAW_AAC},
        {MFMediaType_Audio, MFAudioFormat_ADTS},
    };
    MFT_REGISTER_TYPE_INFO aac_decoder_mft_outputs[] =
    {
        {MFMediaType_Audio, MFAudioFormat_Float},
        {MFMediaType_Audio, MFAudioFormat_PCM},
    };
    MFT_REGISTER_TYPE_INFO audio_decoder_mft_inputs[] =
    {
        {MFMediaType_Audio, MFAudioFormat_Vorbis},
        {MFMediaType_Audio, MFAudioFormat_Opus},
    };
    MFT_REGISTER_TYPE_INFO audio_decoder_mft_outputs[] =
    {
        {MFMediaType_Audio, MFAudioFormat_Float},
        {MFMediaType_Audio, MFAudioFormat_PCM},
    };
    HRESULT hr;

    TRACE("\n");

    if (FAILED(hr = __wine_register_resources()))
        return hr;
    if (FAILED(hr = MFTRegister(CLSID_MSAACDecMFT, MFT_CATEGORY_AUDIO_DECODER,
            (WCHAR *)L"Microsoft AAC Audio Decoder MFT", MFT_ENUM_FLAG_SYNCMFT,
            ARRAY_SIZE(aac_decoder_mft_inputs), aac_decoder_mft_inputs,
            ARRAY_SIZE(aac_decoder_mft_outputs), aac_decoder_mft_outputs, NULL)))
        return hr;
    if (FAILED(hr = MFTRegister(CLSID_WineAudioDecoder, MFT_CATEGORY_AUDIO_DECODER,
            (WCHAR *)L"Wine Audio Decoder", MFT_ENUM_FLAG_SYNCMFT,
            ARRAY_SIZE(audio_decoder_mft_inputs), audio_decoder_mft_inputs,
            ARRAY_SIZE(audio_decoder_mft_outputs), audio_decoder_mft_outputs, NULL)))
        return hr;

    return S_OK;
}

/***********************************************************************
 *              DllUnregisterServer (msauddecmft.@)
 */
HRESULT WINAPI DllUnregisterServer(void)
{
    HRESULT hr;

    TRACE("\n");

    if (FAILED(hr = __wine_unregister_resources()))
        return hr;
    if (FAILED(hr = MFTUnregister(CLSID_MSAACDecMFT)))
        return hr;
    if (FAILED(hr = MFTUnregister(CLSID_WineAudioDecoder)))
        return hr;

    return S_OK;
}
