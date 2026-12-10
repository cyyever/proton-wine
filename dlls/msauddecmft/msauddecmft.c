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

#include "audio_decoder.h"

#include "rpcproxy.h"

#include "wine/debug.h"
#include "wine/winedmo_com.h"

WINE_DEFAULT_DEBUG_CHANNEL(dmo);
WINE_DECLARE_DEBUG_CHANNEL(winediag);

static const GUID CLSID_WineAudioDecoder = {0x480b1517,0xc8e9,0x4eaf,{0xb0,0x06,0xe6,0x30,0x07,0x18,0xd8,0x5d}};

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

static const struct winedmo_audio_mft_desc aac_decoder_desc =
{
    .input_formats = (const WAVEFORMATEXTENSIBLE *)aac_decoder_input_types,
    .input_type_count = ARRAY_SIZE(aac_decoder_input_types),
    .aggregatable = FALSE,
    .downmix_stereo = TRUE,
    .fixed_stream_info = TRUE,
};

static const struct winedmo_audio_mft_desc audio_decoder_desc =
{
    .input_formats = audio_decoder_input_types,
    .input_type_count = ARRAY_SIZE(audio_decoder_input_types),
    .aggregatable = FALSE,
    .downmix_stereo = TRUE,
    .fixed_stream_info = TRUE,
};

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

    return audio_decoder_create(&audio_decoder_desc, outer, riid, out);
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

    return audio_decoder_create(&aac_decoder_desc, outer, riid, out);
}

WINEDMO_DEFINE_CLASS_FACTORY_BASE()
WINEDMO_DEFINE_CLASS_FACTORY(aac_decoder_factory, aac_decoder_factory_CreateInstance);
WINEDMO_DEFINE_CLASS_FACTORY(audio_decoder_factory, audio_decoder_factory_CreateInstance);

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
