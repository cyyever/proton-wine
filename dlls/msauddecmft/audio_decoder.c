/*
 * Shared winedmo-backed Audio Decoder MFT core (msauddecmft / wmadmod)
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

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(dmo);

#include "initguid.h"

DEFINE_MEDIATYPE_GUID(MFAudioFormat_RAW_AAC, WAVE_FORMAT_RAW_AAC1);

#define NEXT_WAVEFORMATEXTENSIBLE(format) (WAVEFORMATEXTENSIBLE *)((BYTE *)(&(format)->Format + 1) + (format)->Format.cbSize)

static const WAVEFORMATEXTENSIBLE audio_decoder_output_types[] =
{
    {.Format = {.wFormatTag = WAVE_FORMAT_IEEE_FLOAT, .wBitsPerSample = 32, .nSamplesPerSec = 48000, .nChannels = 2,
                .cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)}},
    {.Format = {.wFormatTag = WAVE_FORMAT_PCM, .wBitsPerSample = 16, .nSamplesPerSec = 48000, .nChannels = 2,
                .cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)}},
};

static const GUID *const audio_decoder_output_subtypes[] =
{
    &MFAudioFormat_Float,
    &MFAudioFormat_PCM,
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

static inline struct audio_decoder *impl_from_IUnknown(IUnknown *iface)
{
    return CONTAINING_RECORD(iface, struct audio_decoder, IUnknown_inner);
}

static inline struct audio_decoder *impl_from_IMFTransform(IMFTransform *iface)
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

HRESULT audio_decoder_create_from_wfx(const GUID *in_subtype, const WAVEFORMATEX *in_wfx, UINT32 in_cb_format,
        const GUID *out_subtype, const WAVEFORMATEX *out_wfx, UINT32 out_cb_format,
        struct winedmo_decoder *out_dec)
{
    struct winedmo_audio_decoder_config cfg = {0};
    const BYTE *extradata = NULL;
    UINT32 extradata_size = 0;
    NTSTATUS status;

    out_dec->handle = 0;

    if (!in_wfx || in_cb_format < sizeof(WAVEFORMATEX) ||
        !out_wfx || out_cb_format < sizeof(WAVEFORMATEX))
        return MF_E_INVALIDMEDIATYPE;

    cfg.subtype = *in_subtype;
    cfg.channels = in_wfx->nChannels;
    cfg.sample_rate = in_wfx->nSamplesPerSec;
    cfg.bits_per_sample = in_wfx->wBitsPerSample;
    cfg.block_align = in_wfx->nBlockAlign;
    cfg.avg_bytes_per_sec = in_wfx->nAvgBytesPerSec;

    if (in_wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && in_wfx->cbSize >= 22 &&
            in_cb_format >= sizeof(WAVEFORMATEXTENSIBLE))
        cfg.channel_mask = ((const WAVEFORMATEXTENSIBLE *)in_wfx)->dwChannelMask;

    if (in_wfx->cbSize && in_cb_format > sizeof(WAVEFORMATEX))
    {
        UINT32 avail = in_cb_format - sizeof(WAVEFORMATEX);
        extradata = (const BYTE *)(in_wfx + 1);
        extradata_size = in_wfx->cbSize < avail ? in_wfx->cbSize : avail;
    }

    if (IsEqualGUID(out_subtype, &MFAudioFormat_Float))
        cfg.output.format_tag = WAVE_FORMAT_IEEE_FLOAT;
    else if (IsEqualGUID(out_subtype, &MFAudioFormat_PCM))
        cfg.output.format_tag = WAVE_FORMAT_PCM;
    else
        return MF_E_INVALIDMEDIATYPE;

    cfg.output.channels = out_wfx->nChannels;
    cfg.output.sample_rate = out_wfx->nSamplesPerSec;
    cfg.output.bits_per_sample = out_wfx->wBitsPerSample
            ? out_wfx->wBitsPerSample
            : (cfg.output.format_tag == WAVE_FORMAT_IEEE_FLOAT ? 32 : 16);
    if (out_wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && out_wfx->cbSize >= 22 &&
            out_cb_format >= sizeof(WAVEFORMATEXTENSIBLE))
        cfg.output.channel_mask = ((const WAVEFORMATEXTENSIBLE *)out_wfx)->dwChannelMask;

    status = winedmo_audio_decoder_create(&cfg, extradata, extradata_size, out_dec);
    if (status)
    {
        WARN("winedmo_audio_decoder_create failed, status %#lx.\n", status);
        return MF_E_INVALIDMEDIATYPE;
    }

    return S_OK;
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
        /* MFAudioFormat_RAW_AAC, MFAudioFormat_ADTS, Vorbis, Opus, WMA use 0-byte offset. */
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

static HRESULT WINAPI unknown_QueryInterface(IUnknown *iface, REFIID iid, void **out)
{
    struct audio_decoder *decoder = impl_from_IUnknown(iface);

    TRACE("iface %p, iid %s, out %p.\n", iface, debugstr_guid(iid), out);

    if (IsEqualGUID(iid, &IID_IUnknown))
        *out = &decoder->IUnknown_inner;
    else if (IsEqualGUID(iid, &IID_IMFTransform))
        *out = &decoder->IMFTransform_iface;
    else if (decoder->desc->query_interface
            && SUCCEEDED(decoder->desc->query_interface(decoder, iid, out)))
        return S_OK;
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
    struct audio_decoder *decoder = impl_from_IUnknown(iface);
    ULONG refcount = InterlockedIncrement(&decoder->refcount);
    TRACE("iface %p increasing refcount to %lu.\n", decoder, refcount);
    return refcount;
}

static ULONG WINAPI unknown_Release(IUnknown *iface)
{
    struct audio_decoder *decoder = impl_from_IUnknown(iface);
    ULONG refcount = InterlockedDecrement(&decoder->refcount);

    TRACE("iface %p decreasing refcount to %lu.\n", decoder, refcount);

    if (!refcount)
    {
        if (decoder->desc->cleanup)
            decoder->desc->cleanup(decoder);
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

static const IUnknownVtbl unknown_vtbl =
{
    unknown_QueryInterface,
    unknown_AddRef,
    unknown_Release,
};

static HRESULT WINAPI transform_QueryInterface(IMFTransform *iface, REFIID iid, void **out)
{
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
    return IUnknown_QueryInterface(decoder->outer, iid, out);
}

static ULONG WINAPI transform_AddRef(IMFTransform *iface)
{
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
    return IUnknown_AddRef(decoder->outer);
}

static ULONG WINAPI transform_Release(IMFTransform *iface)
{
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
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

static HRESULT transform_GetInputStreamInfo_locked(struct audio_decoder *decoder, DWORD id,
        MFT_INPUT_STREAM_INFO *info)
{
    if (decoder->desc->fixed_stream_info)
    {
        if (id)
            return MF_E_INVALIDSTREAMNUMBER;

        memset(info, 0, sizeof(*info));
        info->dwFlags = MFT_INPUT_STREAM_WHOLE_SAMPLES | MFT_INPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER
                | MFT_INPUT_STREAM_FIXED_SAMPLE_SIZE | MFT_INPUT_STREAM_HOLDS_BUFFERS;
        return S_OK;
    }

    if (!decoder->input_type || !decoder->output_type)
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
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, info %p.\n", iface, id, info);

    EnterCriticalSection(&decoder->cs);
    hr = transform_GetInputStreamInfo_locked(decoder, id, info);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_GetOutputStreamInfo_locked(struct audio_decoder *decoder, DWORD id,
        MFT_OUTPUT_STREAM_INFO *info)
{
    if (decoder->desc->fixed_stream_info)
    {
        if (id)
            return MF_E_INVALIDSTREAMNUMBER;

        memset(info, 0, sizeof(*info));
        info->dwFlags = MFT_OUTPUT_STREAM_WHOLE_SAMPLES;
        info->cbSize = 0xc000;
        return S_OK;
    }

    if (!decoder->input_type || !decoder->output_type)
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
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, info %p.\n", iface, id, info);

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
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
    const WAVEFORMATEXTENSIBLE *format = decoder->desc->input_formats;
    UINT count = decoder->desc->input_type_count;

    TRACE("iface %p, id %#lx, index %#lx, type %p.\n", iface, id, index, type);

    if (!format)
        return E_NOTIMPL;

    *type = NULL;
    if (id)
        return MF_E_INVALIDSTREAMNUMBER;
    for (; index > 0 && count > 0; index--, count--)
        format = NEXT_WAVEFORMATEXTENSIBLE(format);
    return count ? MFCreateAudioMediaType(&format->Format, (IMFAudioMediaType **)type) : MF_E_NO_MORE_TYPES;
}

static HRESULT transform_GetOutputAvailableType_locked(struct audio_decoder *decoder, DWORD id, DWORD index,
        IMFMediaType **type)
{
    UINT32 channel_count = 0, sample_rate = 0;
    IMFMediaType *media_type;
    HRESULT hr;

    if (!decoder->desc->downmix_stereo)
    {
        UINT32 sample_size, block_alignment;
        const GUID *output_type;

        if (!decoder->input_type)
            return MF_E_TRANSFORM_TYPE_NOT_SET;

        *type = NULL;
        if (index >= ARRAY_SIZE(audio_decoder_output_subtypes))
            return MF_E_NO_MORE_TYPES;
        output_type = audio_decoder_output_subtypes[index];

        if (FAILED(hr = MFCreateMediaType(&media_type)))
            return hr;

        if (FAILED(hr = IMFMediaType_SetGUID(media_type, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio)))
            goto done;
        if (FAILED(hr = IMFMediaType_SetGUID(media_type, &MF_MT_SUBTYPE, output_type)))
            goto done;

        sample_size = IsEqualGUID(output_type, &MFAudioFormat_Float) ? 32 : 16;
        if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_BITS_PER_SAMPLE, sample_size)))
            goto done;

        IMFMediaType_GetUINT32(decoder->input_type, &MF_MT_AUDIO_NUM_CHANNELS, &channel_count);
        IMFMediaType_GetUINT32(decoder->input_type, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &sample_rate);

        if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_NUM_CHANNELS, channel_count)))
            goto done;
        if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_SAMPLES_PER_SECOND, sample_rate)))
            goto done;

        block_alignment = sample_size * channel_count / 8;
        if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_BLOCK_ALIGNMENT, block_alignment)))
            goto done;
        if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, sample_rate * block_alignment)))
            goto done;

        if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_ALL_SAMPLES_INDEPENDENT, 1)))
            goto done;
        if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_FIXED_SIZE_SAMPLES, 1)))
            goto done;
        if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_AUDIO_PREFER_WAVEFORMATEX, 1)))
            goto done;

        goto done;
    }

    {
        WAVEFORMATEXTENSIBLE wfx;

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
    }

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
    GUID subtype = {0};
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
        decoder->input_buf_size = 0;
        decoder->output_buf_size = 0;
        if (decoder->desc->on_set_output_type)
            decoder->desc->on_set_output_type(decoder, NULL);
        if (decoder->desc->on_set_input_type)
            decoder->desc->on_set_input_type(decoder, NULL);
        return S_OK;
    }

    if (decoder->desc->require_wma_attrs)
    {
        MF_ATTRIBUTE_TYPE item_type;
        UINT32 block_alignment;
        GUID major;
        ULONG i;

        if (FAILED(hr = IMFMediaType_GetGUID(type, &MF_MT_MAJOR_TYPE, &major)) ||
            FAILED(hr = IMFMediaType_GetGUID(type, &MF_MT_SUBTYPE, &subtype)))
            return hr;
        if (!IsEqualGUID(&major, &MFMediaType_Audio))
            return MF_E_INVALIDMEDIATYPE;

        for (i = 0; i < decoder->desc->input_type_count; ++i)
            if (IsEqualGUID(&subtype, decoder->desc->input_subtypes[i]))
                break;
        if (i == decoder->desc->input_type_count)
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
        if (decoder->output_type)
        {
            IMFMediaType_Release(decoder->output_type);
            decoder->output_type = NULL;
        }
        if (decoder->input_type)
        {
            IMFMediaType_Release(decoder->input_type);
            decoder->input_type = NULL;
        }
        if (decoder->desc->on_set_output_type)
            decoder->desc->on_set_output_type(decoder, NULL);
        if (decoder->desc->on_set_input_type)
        {
            if (FAILED(hr = decoder->desc->on_set_input_type(decoder, type)))
                return hr;
        }
        else
        {
            if (FAILED(hr = MFCreateMediaType(&decoder->input_type)))
                return hr;
            if (FAILED(hr = IMFMediaType_CopyAllItems(type, (IMFAttributes *)decoder->input_type)))
            {
                IMFMediaType_Release(decoder->input_type);
                decoder->input_type = NULL;
                return hr;
            }
        }
        decoder->input_buf_size = block_alignment;
        return S_OK;
    }

    {
        UINT32 size, count = decoder->desc->input_type_count;
        const WAVEFORMATEXTENSIBLE *format;
        WAVEFORMATEXTENSIBLE *wfx_alloc, wfx;
        UINT32 payload_type = 0, user_data_size = 0;

        if (FAILED(hr = MFCreateWaveFormatExFromMFMediaType(type, (WAVEFORMATEX **)&wfx_alloc, &size,
                MFWaveFormatExConvertFlag_ForceExtensible)))
            return hr;
        wfx = *wfx_alloc;
        CoTaskMemFree(wfx_alloc);

        for (format = decoder->desc->input_formats; count > 0 && !matches_format(format, &wfx); count--)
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
    HRESULT hr;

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
        decoder->output_buf_size = 0;
        if (decoder->desc->on_set_output_type)
            decoder->desc->on_set_output_type(decoder, NULL);
        return S_OK;
    }

    if (!decoder->input_type)
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    if (decoder->desc->require_wma_attrs)
    {
        UINT32 channel_count, block_alignment;
        MF_ATTRIBUTE_TYPE item_type;
        GUID major, subtype;
        ULONG i;

        if (FAILED(hr = IMFMediaType_GetGUID(type, &MF_MT_MAJOR_TYPE, &major)) ||
            FAILED(hr = IMFMediaType_GetGUID(type, &MF_MT_SUBTYPE, &subtype)))
            return hr;
        if (!IsEqualGUID(&major, &MFMediaType_Audio))
            return MF_E_INVALIDMEDIATYPE;

        for (i = 0; i < ARRAY_SIZE(audio_decoder_output_subtypes); ++i)
            if (IsEqualGUID(&subtype, audio_decoder_output_subtypes[i]))
                break;
        if (i == ARRAY_SIZE(audio_decoder_output_subtypes))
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

        if (decoder->output_type)
        {
            IMFMediaType_Release(decoder->output_type);
            decoder->output_type = NULL;
        }
        if (decoder->desc->on_set_output_type)
        {
            if (FAILED(hr = decoder->desc->on_set_output_type(decoder, type)))
                return hr;
        }
        else
        {
            if (FAILED(hr = MFCreateMediaType(&decoder->output_type)))
                return hr;
            if (FAILED(hr = IMFMediaType_CopyAllItems(type, (IMFAttributes *)decoder->output_type)))
                goto failed;
        }

        decoder->output_buf_size = 1024 * block_alignment * channel_count;
        if (decoder->output_buf_size < 0x10000)
            decoder->output_buf_size = 0x10000;

        if (FAILED(hr = try_create_winedmo_decoder(decoder)))
            goto failed;

        return S_OK;
    }

    {
        WAVEFORMATEXTENSIBLE *format, wfx;
        UINT32 size;
        ULONG i;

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
    }

failed:
    if (decoder->output_type)
    {
        IMFMediaType_Release(decoder->output_type);
        decoder->output_type = NULL;
    }
    if (decoder->desc->on_set_output_type)
        decoder->desc->on_set_output_type(decoder, NULL);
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

static HRESULT clone_media_type(IMFMediaType *src, IMFMediaType **out)
{
    IMFMediaType *type;
    HRESULT hr;

    if (FAILED(hr = MFCreateMediaType(&type)))
        return hr;
    if (SUCCEEDED(hr = IMFMediaType_CopyAllItems(src, (IMFAttributes *)type)))
        IMFMediaType_AddRef((*out = type));
    IMFMediaType_Release(type);
    return hr;
}

static HRESULT WINAPI transform_GetInputCurrentType(IMFTransform *iface, DWORD id, IMFMediaType **out)
{
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, out %p.\n", iface, id, out);

    EnterCriticalSection(&decoder->cs);
    if (id)
        hr = MF_E_INVALIDSTREAMNUMBER;
    else if (!decoder->input_type)
        hr = MF_E_TRANSFORM_TYPE_NOT_SET;
    else
        hr = clone_media_type(decoder->input_type, out);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT WINAPI transform_GetOutputCurrentType(IMFTransform *iface, DWORD id, IMFMediaType **out)
{
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, out %p.\n", iface, id, out);

    EnterCriticalSection(&decoder->cs);
    if (id)
        hr = MF_E_INVALIDSTREAMNUMBER;
    else if (!decoder->output_type)
        hr = MF_E_TRANSFORM_TYPE_NOT_SET;
    else
        hr = clone_media_type(decoder->output_type, out);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT WINAPI transform_GetInputStatus(IMFTransform *iface, DWORD id, DWORD *flags)
{
    struct audio_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, flags %p.\n", iface, id, flags);

    EnterCriticalSection(&decoder->cs);
    if (id)
        hr = MF_E_INVALIDSTREAMNUMBER;
    else if (!decoder->decoder.handle)
        hr = MF_E_TRANSFORM_TYPE_NOT_SET;
    else
    {
        *flags = MFT_INPUT_STATUS_ACCEPT_DATA;
        hr = S_OK;
    }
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
    TRACE("iface %p, lower %s, upper %s.\n", iface, wine_dbgstr_longlong(lower), wine_dbgstr_longlong(upper));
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
    if (decoder->desc->strict_process_message && !decoder->decoder.handle)
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    switch (message)
    {
    case MFT_MESSAGE_COMMAND_DRAIN:
        if (!decoder->decoder.handle)
            return S_OK;
        return winedmo_audio_decoder_drain(decoder->decoder) ? E_FAIL : S_OK;

    case MFT_MESSAGE_COMMAND_FLUSH:
        if (!decoder->decoder.handle)
            return S_OK;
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

    TRACE("iface %p, message %#x, param %p.\n", iface, message, (void *)param);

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

    if (decoder->desc->require_wma_attrs)
    {
        MFT_INPUT_STREAM_INFO info;
        DWORD total_length = 0;

        if (FAILED(hr = transform_GetInputStreamInfo_locked(decoder, 0, &info))
                || FAILED(hr = IMFSample_GetTotalLength(sample, &total_length)))
            return hr;

        /* WMA transform uses fixed size input samples and ignores samples with invalid sizes */
        if (info.cbSize && (total_length % info.cbSize))
            return S_OK;
    }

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
    {
        if (decoder->desc->null_output_need_more)
        {
            samples[0].dwStatus = MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE;
            return MF_E_TRANSFORM_NEED_MORE_INPUT;
        }
        return E_INVALIDARG;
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

void audio_decoder_init(struct audio_decoder *decoder, const struct winedmo_audio_mft_desc *desc,
        IUnknown *outer)
{
    decoder->IUnknown_inner.lpVtbl = &unknown_vtbl;
    decoder->IMFTransform_iface.lpVtbl = &transform_vtbl;
    decoder->outer = outer ? outer : &decoder->IUnknown_inner;
    decoder->refcount = 1;
    decoder->desc = desc;
    InitializeCriticalSection(&decoder->cs);
}

HRESULT audio_decoder_create(const struct winedmo_audio_mft_desc *desc, IUnknown *outer,
        REFIID riid, void **out)
{
    struct audio_decoder *decoder;
    HRESULT hr;

    if (outer)
    {
        if (!desc->aggregatable)
        {
            *out = NULL;
            return CLASS_E_NOAGGREGATION;
        }
        if (!IsEqualGUID(riid, &IID_IUnknown))
            return E_NOINTERFACE;
    }

    *out = NULL;
    if (!(decoder = calloc(1, sizeof(*decoder))))
        return E_OUTOFMEMORY;

    audio_decoder_init(decoder, desc, outer);

    hr = IUnknown_QueryInterface(&decoder->IUnknown_inner, riid, out);
    IUnknown_Release(&decoder->IUnknown_inner);
    return hr;
}
