/*
 * Per-stream PCM volume scaling helpers for winecoreaudio.drv.
 * Kept header-only with zero Wine/CoreAudio dependencies so host unit tests
 * can exercise the exact production implementation across all PCM formats.
 */
#ifndef __WINECOREAUDIO_VOLUME_SCALE_H
#define __WINECOREAUDIO_VOLUME_SCALE_H

#include <stdckdint.h>
#include <stddef.h>
#include <stdint.h>

enum ca_sample_format : uint8_t
{
    CA_FMT_OTHER = 0,
    CA_FMT_FLOAT32,
    CA_FMT_PCM8,
    CA_FMT_PCM16,
    CA_FMT_PCM24,
    CA_FMT_PCM32,
};

[[nodiscard]] static inline float ca_clamp_gain(float v)
{
    return (v > 0.0f && v < 1e20f) ? v : 0.0f;
}

static inline void ca_compute_channel_gains(unsigned int nch, float master,
        const float *session_vols, const float *stream_vols,
        float *out_gains, bool *out_unity, bool *out_muted)
{
    bool all_unity = true, all_muted = true;
    unsigned int ch;

    master = ca_clamp_gain(master);
    for (ch = 0; ch < nch; ++ch)
    {
        auto sv = session_vols ? ca_clamp_gain(session_vols[ch]) : 1.0f;
        auto cv = stream_vols ? ca_clamp_gain(stream_vols[ch]) : 1.0f;
        auto g = master * sv * cv;

        if (!(g > 0.0f) || !(g < 1e20f)) g = 0.0f;
        out_gains[ch] = g;
        if (g != 1.0f) all_unity = false;
        if (g != 0.0f) all_muted = false;
    }
    *out_unity = all_unity;
    *out_muted = all_muted;
}

static inline void ca_scale_pcm_frames(void *buf, unsigned int frames,
        unsigned int nch, enum ca_sample_format fmt, const float *gains)
{
    size_t total_samples = 0;
    unsigned int f, ch;

    if (!frames || !nch || !gains) return;
    if (ckd_mul(&total_samples, (size_t)frames, (size_t)nch)) return;

    switch (fmt)
    {
    case CA_FMT_FLOAT32:
    {
        auto s = (float *)buf;
        for (f = 0; f < frames; ++f)
            for (ch = 0; ch < nch; ++ch)
                s[(size_t)f * nch + ch] *= gains[ch];
        break;
    }
    case CA_FMT_PCM16:
    {
        auto s = (int16_t *)buf;
        for (f = 0; f < frames; ++f)
        {
            for (ch = 0; ch < nch; ++ch)
            {
                auto idx = (size_t)f * nch + ch;
                auto v = (double)s[idx] * (double)gains[ch];
                if (!(v == v)) v = 0.0;
                else if (v > 32'767.0) v = 32'767.0;
                else if (v < -32'768.0) v = -32'768.0;
                s[idx] = (int16_t)(v >= 0.0 ? v + 0.5 : v - 0.5);
            }
        }
        break;
    }
    case CA_FMT_PCM24:
    {
        auto p = (uint8_t *)buf;
        size_t total_bytes = 0;
        if (ckd_mul(&total_bytes, total_samples, (size_t)3)) return;
        for (f = 0; f < frames; ++f)
        {
            for (ch = 0; ch < nch; ++ch)
            {
                auto off = ((size_t)f * nch + ch) * 3;
                uint32_t u = (uint32_t)p[off]
                           | ((uint32_t)p[off + 1] << 8)
                           | ((uint32_t)p[off + 2] << 16);
                auto raw = (int32_t)(u ^ 0x80'0000u) - 0x80'0000;
                auto v = (double)raw * (double)gains[ch];
                uint32_t out;
                if (!(v == v)) v = 0.0;
                else if (v > 8'388'607.0) v = 8'388'607.0;
                else if (v < -8'388'608.0) v = -8'388'608.0;
                out = (uint32_t)(int32_t)(v >= 0.0 ? v + 0.5 : v - 0.5);
                p[off]     = (uint8_t)(out & 0xffu);
                p[off + 1] = (uint8_t)((out >> 8) & 0xffu);
                p[off + 2] = (uint8_t)((out >> 16) & 0xffu);
            }
        }
        break;
    }
    case CA_FMT_PCM32:
    {
        auto s = (int32_t *)buf;
        for (f = 0; f < frames; ++f)
        {
            for (ch = 0; ch < nch; ++ch)
            {
                auto idx = (size_t)f * nch + ch;
                auto v = (double)s[idx] * (double)gains[ch];
                if (!(v == v)) v = 0.0;
                else if (v > 2'147'483'647.0) v = 2'147'483'647.0;
                else if (v < -2'147'483'648.0) v = -2'147'483'648.0;
                s[idx] = (int32_t)(v >= 0.0 ? v + 0.5 : v - 0.5);
            }
        }
        break;
    }
    case CA_FMT_PCM8:
    {
        auto s = (uint8_t *)buf;
        for (f = 0; f < frames; ++f)
        {
            for (ch = 0; ch < nch; ++ch)
            {
                auto idx = (size_t)f * nch + ch;
                auto v = ((double)s[idx] - 128.0) * (double)gains[ch] + 128.0;
                if (!(v == v)) v = 128.0;
                else if (v > 255.0) v = 255.0;
                else if (v < 0.0) v = 0.0;
                s[idx] = (uint8_t)(v + 0.5);
            }
        }
        break;
    }
    default:
        break;
    }
}

[[nodiscard]] static inline bool ca_gains_uniform(unsigned int nch, const float *gains, float *out_gain)
{
    unsigned int ch;

    if (!nch || !gains) return false;
    for (ch = 1; ch < nch; ++ch)
        if (gains[ch] != gains[0])
            return false;
    if (out_gain) *out_gain = gains[0];
    return true;
}

static inline void ca_fade_pcm_frames(void *buf, unsigned int frames,
        unsigned int nch, enum ca_sample_format fmt, bool fade_in)
{
    size_t total_samples = 0;
    unsigned int f, ch;

    if (!frames || !nch) return;
    if (ckd_mul(&total_samples, (size_t)frames, (size_t)nch)) return;

    switch (fmt)
    {
    case CA_FMT_FLOAT32:
    {
        auto s = (float *)buf;
        auto inv = 1.0f / (float)frames;
        for (f = 0; f < frames; ++f)
        {
            auto g = fade_in ? ((float)f * inv) : ((float)(frames - 1 - f) * inv);
            for (ch = 0; ch < nch; ++ch)
                s[(size_t)f * nch + ch] *= g;
        }
        break;
    }
    case CA_FMT_PCM16:
    {
        auto s = (int16_t *)buf;
        auto inv = 1.0 / (double)frames;
        for (f = 0; f < frames; ++f)
        {
            auto g = fade_in ? ((double)f * inv) : ((double)(frames - 1 - f) * inv);
            for (ch = 0; ch < nch; ++ch)
            {
                auto idx = (size_t)f * nch + ch;
                auto v = (double)s[idx] * g;
                s[idx] = (int16_t)(v >= 0.0 ? v + 0.5 : v - 0.5);
            }
        }
        break;
    }
    default:
        break;
    }
}

#endif /* __WINECOREAUDIO_VOLUME_SCALE_H */
