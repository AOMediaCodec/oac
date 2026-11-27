/*  Copyright (c) 2026, Alliance for Open Media
    All rights reserved. */
/*
    Redistribution and use in source and binary forms, with or without
    modification, are permitted (subject to the limitations in the
    disclaimer below) provided that the following conditions are met:

    - Redistributions of source code must retain the above copyright
    notice, this list of conditions and the following disclaimer.

    - Redistributions in binary form must reproduce the above copyright
    notice, this list of conditions and the following disclaimer in the
    documentation and/or other materials provided with the distribution.

    - Neither the name of the Alliance for Open Media nor the names of
    its contributors may be used to endorse or promote products derived
    from this software without specific prior written permission.

    NO EXPRESS OR IMPLIED LICENSES TO ANY PARTY'S PATENT RIGHTS ARE
    GRANTED BY THIS LICENSE. THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT
    HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED
    WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
    OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
    DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS
    BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY,
    OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT
    OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR
    BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
    LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
    NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
    SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

/* Copyright (c) 2011 Xiph.Org Foundation
   Written by Jean-Marc Valin */
/*
   Redistribution and use in source and binary forms, with or without
   modification, are permitted provided that the following conditions
   are met:

   - Redistributions of source code must retain the above copyright
   notice, this list of conditions and the following disclaimer.

   - Redistributions in binary form must reproduce the above copyright
   notice, this list of conditions and the following disclaimer in the
   documentation and/or other materials provided with the distribution.

   THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
   ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
   LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
   A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER
   OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
   EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
   PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
   PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
   LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
   NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
   SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifdef HAVE_CONFIG_H
# include "config.h"
#endif

#include "oac_multistream.h"
#include "oac.h"
#include "oac_private.h"
#include "stack_alloc.h"
#include <stdarg.h>
#include "float_cast.h"
#include "os_support.h"
#include "mathops.h"
#include "mdct.h"
#include "modes.h"
#include "bands.h"
#include "quant_bands.h"
#include "pitch.h"

typedef struct {
    int nb_streams;
    int nb_coupled_streams;
    unsigned char mapping[8];
} VorbisLayout;

/* Index is nb_channel-1*/
static const VorbisLayout vorbis_mappings[8] = {
    {1, 0, {0}},                        /* 1: mono */
    {1, 1, {0, 1}},                     /* 2: stereo */
    {2, 1, {0, 2, 1}},                  /* 3: 1-d surround */
    {2, 2, {0, 1, 2, 3}},               /* 4: quadraphonic surround */
    {3, 2, {0, 4, 1, 2, 3}},            /* 5: 5-channel surround */
    {4, 2, {0, 4, 1, 2, 3, 5}},         /* 6: 5.1 surround */
    {4, 3, {0, 4, 1, 2, 3, 5, 6}},      /* 7: 6.1 surround */
    {5, 3, {0, 6, 1, 2, 3, 4, 5, 7}},   /* 8: 7.1 surround */
};

#ifdef ENABLE_QEXT
# define MAX_OVERLAP 240
#else
# define MAX_OVERLAP 120
#endif

static oac_val32 *oaci_ms_get_preemph_mem(OacMSEncoder *st) {
    int s;
    char *ptr;
    int coupled_size, mono_size;

    coupled_size = oac_encoder_init(NULL, st->Fs, 2, OAC_FORMAT_STANDARD, st->application);
    mono_size = oac_encoder_init(NULL, st->Fs, 1, OAC_FORMAT_STANDARD, st->application);
    ptr = (char*)st + oaci_align(sizeof(OacMSEncoder));
    for (s = 0; s < st->layout.nb_streams; s++) {
        if (s < st->layout.nb_coupled_streams)
            ptr += oaci_align(coupled_size);
        else
            ptr += oaci_align(mono_size);
    }
    /* void* cast avoids clang -Wcast-oaci_align warning */
    return (oac_val32*)(void*)(ptr + st->layout.nb_channels*MAX_OVERLAP*sizeof(oac_val32));
}

static oac_val32 *oaci_ms_get_window_mem(OacMSEncoder *st) {
    int s;
    char *ptr;
    int coupled_size, mono_size;

    coupled_size = oac_encoder_init(NULL, st->Fs, 2, OAC_FORMAT_STANDARD, st->application);
    mono_size = oac_encoder_init(NULL, st->Fs, 1, OAC_FORMAT_STANDARD, st->application);
    ptr = (char*)st + oaci_align(sizeof(OacMSEncoder));
    for (s = 0; s < st->layout.nb_streams; s++) {
        if (s < st->layout.nb_coupled_streams)
            ptr += oaci_align(coupled_size);
        else
            ptr += oaci_align(mono_size);
    }
    /* void* cast avoids clang -Wcast-oaci_align warning */
    return (oac_val32*)(void*)ptr;
}

static int oaci_validate_ambisonics(int nb_channels, int *nb_streams, int *nb_coupled_streams) {
    int order_plus_one;
    int acn_channels;
    int nondiegetic_channels;

    if (nb_channels < 1 || nb_channels > 227)
        return 0;

    order_plus_one = oaci_isqrt32(nb_channels);
    acn_channels = order_plus_one*order_plus_one;
    nondiegetic_channels = nb_channels - acn_channels;

    if (nondiegetic_channels != 0 && nondiegetic_channels != 2)
        return 0;

    if (nb_streams)
        *nb_streams = acn_channels + (nondiegetic_channels != 0);
    if (nb_coupled_streams)
        *nb_coupled_streams = nondiegetic_channels != 0;
    return 1;
}

static int oaci_validate_encoder_layout(const ChannelLayout *layout) {
    int s;
    for (s = 0; s < layout->nb_streams; s++) {
        if (s < layout->nb_coupled_streams) {
            if (oaci_get_left_channel(layout, s, -1) == -1)
                return 0;
            if (oaci_get_right_channel(layout, s, -1) == -1)
                return 0;
        } else {
            if (oaci_get_mono_channel(layout, s, -1) == -1)
                return 0;
        }
    }
    return 1;
}

static void oaci_channel_pos(int channels, int pos[8]) {
    /* Position in the mix: 0 don't mix, 1: left, 2: center, 3:right */
    if (channels == 4) {
        pos[0] = 1;
        pos[1] = 3;
        pos[2] = 1;
        pos[3] = 3;
    } else if (channels == 3 || channels == 5 || channels == 6) {
        pos[0] = 1;
        pos[1] = 2;
        pos[2] = 3;
        pos[3] = 1;
        pos[4] = 3;
        pos[5] = 0;
    } else if (channels == 7) {
        pos[0] = 1;
        pos[1] = 2;
        pos[2] = 3;
        pos[3] = 1;
        pos[4] = 3;
        pos[5] = 2;
        pos[6] = 0;
    } else if (channels == 8) {
        pos[0] = 1;
        pos[1] = 2;
        pos[2] = 3;
        pos[3] = 1;
        pos[4] = 3;
        pos[5] = 1;
        pos[6] = 3;
        pos[7] = 0;
    }
}

#if 1
/* Computes a rough approximation of log2(2^a + 2^b) */
static celt_glog oaci_logSum(celt_glog a, celt_glog b) {
    celt_glog max;
    celt_glog diff;
    oac_int32 frac;
    static const celt_glog diff_table[17] = {
        GCONST(0.5000000f), GCONST(0.2924813f), GCONST(0.1609640f), GCONST(0.0849625f),
        GCONST(0.0437314f), GCONST(0.0221971f), GCONST(0.0111839f), GCONST(0.0056136f),
        GCONST(0.0028123f)
    };
    int low;
    if (a > b) {
        max = a;
        diff = a - b;
    } else {
        max = b;
        diff = b - a;
    }
    if (diff >= GCONST(8.f))
        return max;
    low = diff>>(DB_SHIFT - 1);
    frac = (diff - ISHL32(low, DB_SHIFT - 1))>>(DB_SHIFT - 16);
    return max + diff_table[low] + (celt_glog)(((oac_int64)frac*(diff_table[low + 1] - diff_table[low]))>>15);
}
#else
oac_val16 oaci_logSum(oac_val16 a, oac_val16 b) {
    return log2(pow(4, a) + pow(4, b))/2;
}
#endif

void oaci_surround_analysis(const CELTMode *celt_mode, const void *pcm, celt_glog *bandLogE, oac_val32 *mem,
                       oac_val32 *preemph_mem,
                       int len, int overlap, int channels, int rate, oac_copy_channel_in_func copy_channel_in,
                       int arch) {
    int c;
    int i;
    int LM;
    int pos[8] = {0};
    int upsample;
    int frame_size;
    int freq_size;
    celt_glog channel_offset;
    oac_val32 bandE[21];
    celt_glog maskLogE[3][21];
    VARDECL(oac_val32, in);
    VARDECL(oac_res, x);
    VARDECL(oac_val32, freq);
    SAVE_STACK;

    upsample = oaci_resampling_factor(rate);
    frame_size = len*upsample;

    /* LM = log2(frame_size / 120) */
    for (LM = 0; LM < celt_mode->maxLM; LM++)
        if (celt_mode->shortMdctSize<<LM == frame_size)
            break;

    freq_size = celt_mode->shortMdctSize<<LM;

    ALLOC(in, frame_size, oac_val32);
    ALLOC(x, len, oac_res);
    ALLOC(freq, freq_size, oac_val32);

    oaci_channel_pos(channels, pos);

    for (c = 0; c < 3; c++)
        for (i = 0; i < 21; i++)
            maskLogE[c][i] = -GCONST(28.f);

    for (c = 0; c < channels; c++) {
        int frame;
        int nb_frames = frame_size/freq_size;
        celt_assert(nb_frames*freq_size == frame_size);
        (*copy_channel_in)(x, 1, pcm, channels, c, len, NULL);
        oaci_celt_preemphasis(x, in, frame_size, 1, upsample, celt_mode->preemph, preemph_mem + c, 0);
#ifndef FIXED_POINT
        {
            oac_val32 sum;
            sum = oaci_celt_inner_prod(in, in, frame_size, 0);
            /* This should filter out both NaNs and ridiculous signals that could
               cause NaNs further down. */
            if (!(sum < 1e18f) || oaci_celt_isnan(sum)) {
                OAC_CLEAR(in, frame_size);
                preemph_mem[c] = 0;
            }
        }
#endif
        OAC_CLEAR(bandE, 21);
        for (frame = 0; frame < nb_frames; frame++) {
            oac_val32 tmpE[21];
            oaci_clt_mdct_forward(&celt_mode->mdct, in + freq_size*frame, freq, celt_mode->window,
               overlap, celt_mode->maxLM - LM, 1, mem + c*(overlap/2), arch);
            if (upsample != 1) {
                int bound = freq_size/upsample;
                for (i = 0; i < bound; i++)
                    freq[i] *= upsample;
                for (; i < freq_size; i++)
                    freq[i] = 0;
            }

            oaci_compute_band_energies(celt_mode, freq, tmpE, 21, 1, LM, arch);
            /* If we have multiple frames, take the max energy. */
            for (i = 0; i < 21; i++)
                bandE[i] = MAX32(bandE[i], tmpE[i]);
        }
        oaci_amp2Log2(celt_mode, 21, 21, bandE, bandLogE + 21*c, 1);
        /* Apply spreading function with -6 dB/band going up and -12 dB/band going down. */
        for (i = 1; i < 21; i++)
            bandLogE[21*c + i] = MAXG(bandLogE[21*c + i], bandLogE[21*c + i - 1] - GCONST(1.f));
        for (i = 19; i >= 0; i--)
            bandLogE[21*c + i] = MAXG(bandLogE[21*c + i], bandLogE[21*c + i + 1] - GCONST(2.f));
        if (pos[c] == 1) {
            for (i = 0; i < 21; i++)
                maskLogE[0][i] = oaci_logSum(maskLogE[0][i], bandLogE[21*c + i]);
        } else if (pos[c] == 3) {
            for (i = 0; i < 21; i++)
                maskLogE[2][i] = oaci_logSum(maskLogE[2][i], bandLogE[21*c + i]);
        } else if (pos[c] == 2) {
            for (i = 0; i < 21; i++) {
                maskLogE[0][i] = oaci_logSum(maskLogE[0][i], bandLogE[21*c + i] - GCONST(.5f));
                maskLogE[2][i] = oaci_logSum(maskLogE[2][i], bandLogE[21*c + i] - GCONST(.5f));
            }
        }
    }
    for (i = 0; i < 21; i++)
        maskLogE[1][i] = MING(maskLogE[0][i], maskLogE[2][i]);
#ifdef FIXED_POINT
    channel_offset = oaci_celt_log2_db(QCONST32(2.f, 14)/(channels - 1))>>1;
#else
    channel_offset = oaci_float2int((0.5f*(float)((oac_int32)1<<DB_SHIFT))*oaci_celt_log2(2.f/(channels - 1)));
#endif
    for (c = 0; c < 3; c++)
        for (i = 0; i < 21; i++)
            maskLogE[c][i] += channel_offset;
#if 0
    for (c = 0; c < 3; c++) {
        for (i = 0; i < 21; i++)
            printf("%f ", maskLogE[c][i]);
    }
#endif
    for (c = 0; c < channels; c++) {
        celt_glog *mask;
        if (pos[c] != 0) {
            mask = &maskLogE[pos[c] - 1][0];
            for (i = 0; i < 21; i++)
                bandLogE[21*c + i] = bandLogE[21*c + i] - mask[i];
        } else {
            for (i = 0; i < 21; i++)
                bandLogE[21*c + i] = 0;
        }
#if 0
        for (i = 0; i < 21; i++)
            printf("%f ", bandLogE[21*c + i]);
        printf("\n");
#endif
#if 0
        float sum = 0;
        for (i = 0; i < 21; i++)
            sum += bandLogE[21*c + i];
        printf("%f ", sum/(float)QCONST32(21.f, DB_SHIFT));
        printf("\n");
#endif
    }
    RESTORE_STACK;
}

oac_int32 oac_multistream_encoder_get_size(int nb_streams, int nb_coupled_streams) {
    int coupled_size;
    int mono_size;

    if (nb_streams < 1 || nb_coupled_streams > nb_streams || nb_coupled_streams < 0) return 0;
    coupled_size = oac_encoder_get_size(2, OAC_FORMAT_STANDARD);
    mono_size = oac_encoder_get_size(1, OAC_FORMAT_STANDARD);
    return oaci_align(sizeof(OacMSEncoder))
           + nb_coupled_streams*oaci_align(coupled_size)
           + (nb_streams - nb_coupled_streams)*oaci_align(mono_size);
}

oac_int32 oac_multistream_surround_encoder_get_size(int channels, int mapping_family) {
    int nb_streams;
    int nb_coupled_streams;
    oac_int32 size;

    if (mapping_family == 0) {
        if (channels == 1) {
            nb_streams = 1;
            nb_coupled_streams = 0;
        } else if (channels == 2) {
            nb_streams = 1;
            nb_coupled_streams = 1;
        } else
            return 0;
    } else if (mapping_family == 1 && channels <= 8 && channels >= 1) {
        nb_streams = vorbis_mappings[channels - 1].nb_streams;
        nb_coupled_streams = vorbis_mappings[channels - 1].nb_coupled_streams;
    } else if (mapping_family == 255) {
        nb_streams = channels;
        nb_coupled_streams = 0;
    } else if (mapping_family == 2) {
        if (!oaci_validate_ambisonics(channels, &nb_streams, &nb_coupled_streams))
            return 0;
    } else
        return 0;
    size = oac_multistream_encoder_get_size(nb_streams, nb_coupled_streams);
    if (channels > 2) {
        size += channels*(MAX_OVERLAP*sizeof(oac_val32) + sizeof(oac_val32));
    }
    return size;
}

static int oac_multistream_encoder_init_impl(
    OacMSEncoder *st,
    oac_int32 Fs,
    int channels,
    int streams,
    int coupled_streams,
    const unsigned char *mapping,
    int application,
    MappingType mapping_type) {
    int coupled_size;
    int mono_size;
    int i, ret;
    char *ptr;

    /* The multistream API is capped at 255 channels rather than
       OAC_MAX_CHANNELS (256) because the mapping table uses the value 255 to
       mark a channel as silent, so 255 is not usable as a stream index. */
    if ((channels > 255) || (channels < 1) || (coupled_streams > streams)
        || (streams < 1) || (coupled_streams < 0) || (streams > 255 - coupled_streams)
        || (streams + coupled_streams > channels))
        return OAC_BAD_ARG;
    /* The output buffer is split between the streams as they are coded, so a
       stream that cannot code its frame losslessly would fail after the
       streams before it have already moved on. */
    if (application == OAC_APPLICATION_LOSSLESS)
        return OAC_BAD_ARG;

    coupled_size = oac_encoder_init(NULL, Fs, 2, OAC_FORMAT_STANDARD, application);
    if (coupled_size < 0)
        return coupled_size;
    mono_size = oac_encoder_init(NULL, Fs, 1, OAC_FORMAT_STANDARD, application);
    if (mono_size < 0)
        return mono_size;
    if (st == NULL) {
        int surround_size = 0;
        if (mapping_type == MAPPING_TYPE_SURROUND) {
            surround_size = channels*(MAX_OVERLAP*sizeof(oac_val32) + sizeof(oac_val32));
        }

        return oaci_align(sizeof(OacMSEncoder)) + coupled_streams*oaci_align(coupled_size)
               + (streams - coupled_streams)*oaci_align(mono_size) + surround_size;
    }

    st->arch = oac_select_arch();
    st->layout.nb_channels = channels;
    st->layout.nb_streams = streams;
    st->layout.nb_coupled_streams = coupled_streams;
    if (mapping_type != MAPPING_TYPE_SURROUND)
        st->lfe_stream = -1;
    st->bitrate_bps = OAC_AUTO;
    st->application = application;
    st->Fs = Fs;
    st->variable_duration = OAC_FRAMESIZE_ARG;
    for (i = 0; i < st->layout.nb_channels; i++)
        st->layout.mapping[i] = mapping[i];
    if (!oaci_validate_layout(&st->layout))
        return OAC_BAD_ARG;
    if (!oaci_validate_encoder_layout(&st->layout))
        return OAC_BAD_ARG;
    if (mapping_type == MAPPING_TYPE_AMBISONICS
        && !oaci_validate_ambisonics(st->layout.nb_channels, NULL, NULL))
        return OAC_BAD_ARG;
    ptr = (char*)st + oaci_align(sizeof(OacMSEncoder));
    for (i = 0; i < st->layout.nb_coupled_streams; i++) {
        ret = oac_encoder_init((OacEncoder*)ptr, Fs, 2, OAC_FORMAT_STANDARD, application);
        if (ret != OAC_OK) return ret;
        if (i == st->lfe_stream)
            oac_encoder_ctl((OacEncoder*)ptr, OAC_SET_LFE(1));
        ptr += oaci_align(coupled_size);
    }
    for (; i < st->layout.nb_streams; i++) {
        ret = oac_encoder_init((OacEncoder*)ptr, Fs, 1, OAC_FORMAT_STANDARD, application);
        if (ret != OAC_OK) return ret;
        if (i == st->lfe_stream)
            oac_encoder_ctl((OacEncoder*)ptr, OAC_SET_LFE(1));
        ptr += oaci_align(mono_size);
    }
    if (mapping_type == MAPPING_TYPE_SURROUND) {
        OAC_CLEAR(oaci_ms_get_preemph_mem(st), channels);
        OAC_CLEAR(oaci_ms_get_window_mem(st), channels*MAX_OVERLAP);
    }
    st->mapping_type = mapping_type;
    return OAC_OK;
}

int oac_multistream_encoder_init(
    OacMSEncoder *st,
    oac_int32 Fs,
    int channels,
    int streams,
    int coupled_streams,
    const unsigned char *mapping,
    int application) {
    return oac_multistream_encoder_init_impl(st, Fs, channels, streams,
                                             coupled_streams, mapping,
                                             application, MAPPING_TYPE_NONE);
}

int oac_multistream_surround_encoder_init(
    OacMSEncoder *st,
    oac_int32 Fs,
    int channels,
    int mapping_family,
    int *streams,
    int *coupled_streams,
    unsigned char *mapping,
    int application) {
    MappingType mapping_type;
    int lfe_stream;

    if ((channels > 255) || (channels < 1))
        return OAC_BAD_ARG;
    lfe_stream = -1;
    if (mapping_family == 0) {
        if (channels == 1) {
            *streams = 1;
            *coupled_streams = 0;
            mapping[0] = 0;
        } else if (channels == 2) {
            *streams = 1;
            *coupled_streams = 1;
            mapping[0] = 0;
            mapping[1] = 1;
        } else
            return OAC_UNIMPLEMENTED;
    } else if (mapping_family == 1 && channels <= 8 && channels >= 1) {
        int i;
        *streams = vorbis_mappings[channels - 1].nb_streams;
        *coupled_streams = vorbis_mappings[channels - 1].nb_coupled_streams;
        for (i = 0; i < channels; i++)
            mapping[i] = vorbis_mappings[channels - 1].mapping[i];
        if (channels >= 6)
            lfe_stream = *streams - 1;
    } else if (mapping_family == 255) {
        int i;
        *streams = channels;
        *coupled_streams = 0;
        for (i = 0; i < channels; i++)
            mapping[i] = i;
    } else if (mapping_family == 2) {
        int i;
        if (!oaci_validate_ambisonics(channels, streams, coupled_streams))
            return OAC_BAD_ARG;
        for (i = 0; i < (*streams - *coupled_streams); i++)
            mapping[i] = i + (*coupled_streams*2);
        for (i = 0; i < *coupled_streams*2; i++)
            mapping[i + (*streams - *coupled_streams)] = i;
    } else
        return OAC_UNIMPLEMENTED;

    if (channels > 2 && mapping_family == 1) {
        mapping_type = MAPPING_TYPE_SURROUND;
    } else if (mapping_family == 2) {
        mapping_type = MAPPING_TYPE_AMBISONICS;
    } else {
        mapping_type = MAPPING_TYPE_NONE;
    }
    if (st != NULL) {
        st->lfe_stream = lfe_stream;
    }
    return oac_multistream_encoder_init_impl(st, Fs, channels, *streams,
                                             *coupled_streams, mapping,
                                             application, mapping_type);
}

OacMSEncoder *oac_multistream_encoder_create(
    oac_int32 Fs,
    int channels,
    int streams,
    int coupled_streams,
    const unsigned char *mapping,
    int application,
    int *error) {
    int ret;
    OacMSEncoder *st;
    oac_int32 size;
    if ((channels > 255) || (channels < 1) || (coupled_streams > streams)
        || (streams < 1) || (coupled_streams < 0) || (streams > 255 - coupled_streams)
        || (streams + coupled_streams > channels)) {
        if (error)
            *error = OAC_BAD_ARG;
        return NULL;
    }
    size = oac_multistream_encoder_init(NULL, Fs, channels, streams, coupled_streams, mapping, application);
    if (size < 0) {
        if (error)
            *error = size;
        return NULL;
    }
    st = (OacMSEncoder *)oac_alloc(size);
    if (st == NULL) {
        if (error)
            *error = OAC_ALLOC_FAIL;
        return NULL;
    }
    ret = oac_multistream_encoder_init(st, Fs, channels, streams, coupled_streams, mapping, application);
    if (ret != OAC_OK) {
        oac_free(st);
        st = NULL;
    }
    if (error)
        *error = ret;
    return st;
}

OacMSEncoder *oac_multistream_surround_encoder_create(
    oac_int32 Fs,
    int channels,
    int mapping_family,
    int *streams,
    int *coupled_streams,
    unsigned char *mapping,
    int application,
    int *error) {
    int ret;
    oac_int32 size;
    OacMSEncoder *st;
    if ((channels > 255) || (channels < 1)) {
        if (error)
            *error = OAC_BAD_ARG;
        return NULL;
    }
    size = oac_multistream_surround_encoder_init(NULL, Fs, channels, mapping_family, streams, coupled_streams, mapping,
    application);
    if (size < 0) {
        if (error)
            *error = size;
        return NULL;
    }
    st = (OacMSEncoder *)oac_alloc(size);
    if (st == NULL) {
        if (error)
            *error = OAC_ALLOC_FAIL;
        return NULL;
    }
    ret = oac_multistream_surround_encoder_init(st, Fs, channels, mapping_family, streams, coupled_streams, mapping,
    application);
    if (ret != OAC_OK) {
        oac_free(st);
        st = NULL;
    }
    if (error)
        *error = ret;
    return st;
}

static void oaci_surround_rate_allocation(
    OacMSEncoder *st,
    oac_int32 *rate,
    int frame_size,
    oac_int32 Fs) {
    int i;
    oac_int32 channel_rate;
    int stream_offset;
    int lfe_offset;
    int coupled_ratio; /* Q8 */
    int lfe_ratio;    /* Q8 */
    int nb_lfe;
    int nb_uncoupled;
    int nb_coupled;
    int nb_normal;
    oac_int32 channel_offset;
    oac_int32 bitrate;
    int total;

    nb_lfe = (st->lfe_stream != -1);
    nb_coupled = st->layout.nb_coupled_streams;
    nb_uncoupled = st->layout.nb_streams - nb_coupled - nb_lfe;
    nb_normal = 2*nb_coupled + nb_uncoupled;

    /* Give each non-LFE channel enough bits per channel for coding band energy. */
    channel_offset = 40*IMAX(50, Fs/frame_size);

    if (st->bitrate_bps == OAC_AUTO) {
        bitrate = nb_normal*(channel_offset + Fs + 10000) + 8000*nb_lfe;
    } else if (st->bitrate_bps == OAC_BITRATE_MAX) {
        bitrate = nb_normal*CELT_MAX_BITRATE_PER_CHANNEL + nb_lfe*128000;
    } else {
        bitrate = st->bitrate_bps;
    }

    /* Give LFE some basic stream_channel allocation but never exceed 1/20 of the
       total rate for the non-energy part to avoid problems at really low rate. */
    lfe_offset = IMIN(bitrate/20, 3000) + 15*IMAX(50, Fs/frame_size);

    /* We give each stream (coupled or uncoupled) a starting bitrate.
       This models the main saving of coupled channels over uncoupled. */
    stream_offset = (bitrate - channel_offset*nb_normal - lfe_offset*nb_lfe)/nb_normal/2;
    stream_offset = IMAX(0, IMIN(20000, stream_offset));

    /* Coupled streams get twice the mono rate after the offset is allocated. */
    coupled_ratio = 512;
    /* Should depend on the bitrate, for now we assume LFE gets 1/8 the bits of mono */
    lfe_ratio = 32;

    total = (nb_uncoupled<<8)        /* mono */
            + coupled_ratio*nb_coupled /* stereo */
            + nb_lfe*lfe_ratio;
    channel_rate = 256
                   *(oac_int64)(bitrate - lfe_offset*nb_lfe - stream_offset*(nb_coupled + nb_uncoupled)
                                - channel_offset*nb_normal)/total;

    for (i = 0; i < st->layout.nb_streams; i++) {
        if (i < st->layout.nb_coupled_streams)
            rate[i] = 2*channel_offset + IMAX(0, stream_offset + (channel_rate*coupled_ratio>>8));
        else if (i != st->lfe_stream)
            rate[i] = channel_offset + IMAX(0, stream_offset + channel_rate);
        else
            rate[i] = IMAX(0, lfe_offset + (channel_rate*lfe_ratio>>8));
    }
}

static void oaci_ambisonics_rate_allocation(
    OacMSEncoder *st,
    oac_int32 *rate,
    int frame_size,
    oac_int32 Fs) {
    int i;
    oac_int32 total_rate;
    oac_int32 per_stream_rate;

    const int nb_channels = st->layout.nb_streams + st->layout.nb_coupled_streams;

    if (st->bitrate_bps == OAC_AUTO) {
        total_rate = (st->layout.nb_coupled_streams + st->layout.nb_streams)
                     *(Fs + 60*Fs/frame_size) + st->layout.nb_streams*(oac_int32)15000;
    } else if (st->bitrate_bps == OAC_BITRATE_MAX) {
        total_rate = nb_channels*CELT_MAX_BITRATE_PER_CHANNEL;
    } else {
        total_rate = st->bitrate_bps;
    }

    /* Allocate equal number of bits to Ambisonic (uncoupled) and non-diegetic
     * (coupled) streams */
    per_stream_rate = total_rate/st->layout.nb_streams;
    for (i = 0; i < st->layout.nb_streams; i++) {
        rate[i] = per_stream_rate;
    }
}

static oac_int32 oaci_rate_allocation(
    OacMSEncoder *st,
    oac_int32 *rate,
    int frame_size) {
    int i;
    oac_int32 rate_sum = 0;
    oac_int32 Fs;
    char *ptr;

    ptr = (char*)st + oaci_align(sizeof(OacMSEncoder));
    oac_encoder_ctl((OacEncoder*)ptr, OAC_GET_SAMPLE_RATE(&Fs));

    if (st->mapping_type == MAPPING_TYPE_AMBISONICS) {
        oaci_ambisonics_rate_allocation(st, rate, frame_size, Fs);
    } else {
        oaci_surround_rate_allocation(st, rate, frame_size, Fs);
    }

    for (i = 0; i < st->layout.nb_streams; i++) {
        rate[i] = IMAX(rate[i], 500);
        rate_sum += rate[i];
    }
    return rate_sum;
}

int oac_multistream_encode_native
(
    OacMSEncoder *st,
    oac_copy_channel_in_func copy_channel_in,
    const void *pcm,
    int analysis_frame_size,
    unsigned char *data,
    oac_int32 max_data_bytes,
    int lsb_depth,
    downmix_func oaci_downmix,
    int float_api,
    void *user_data) {
    oac_int32 Fs;
    int coupled_size;
    int mono_size;
    int s;
    char *ptr;
    int tot_size;
    VARDECL(oac_res, buf);
    VARDECL(celt_glog, bandSMR);
    VARDECL(unsigned char, tmp_data);
    OacRepacketizer rp;
    oac_int32 vbr;
    const CELTMode *celt_mode = NULL;
    oac_int32 bitrates[256];
    celt_glog bandLogE[42];
    oac_val32 *mem = NULL;
    oac_val32 *preemph_mem = NULL;
    int frame_size;
    oac_int32 rate_sum;
    oac_int32 smallest_packet;
    ALLOC_STACK;

    if (st->mapping_type == MAPPING_TYPE_SURROUND) {
        preemph_mem = oaci_ms_get_preemph_mem(st);
        mem = oaci_ms_get_window_mem(st);
    }

    ptr = (char*)st + oaci_align(sizeof(OacMSEncoder));
    oac_encoder_ctl((OacEncoder*)ptr, OAC_GET_SAMPLE_RATE(&Fs));
    oac_encoder_ctl((OacEncoder*)ptr, OAC_GET_VBR(&vbr));
    if (st->application != OAC_APPLICATION_RESTRICTED_SILK)
        oac_encoder_ctl((OacEncoder*)ptr, CELT_GET_MODE(&celt_mode));

    frame_size = oaci_frame_size_select(st->application, analysis_frame_size, st->variable_duration, Fs);
    if (frame_size <= 0) {
        RESTORE_STACK;
        return OAC_BAD_ARG;
    }

    /* Smallest packet the encoder can produce. */
    smallest_packet = st->layout.nb_streams*2 - 1;
    /* Any sub-packet holding more than one frame carries the extended ToC
       byte. We cannot know each stream's mode decision in advance, and only
       frames longer than 20 ms can ever be split, so reserve the byte for all
       of those. */
    if (frame_size > Fs/50)
        smallest_packet += st->layout.nb_streams;
    if (max_data_bytes < smallest_packet) {
        RESTORE_STACK;
        return OAC_BUFFER_TOO_SMALL;
    }
    ALLOC(buf, 2*frame_size, oac_res);
    ALLOC(tmp_data, oaci_max_frame_bytes(frame_size, Fs, st->layout.nb_coupled_streams > 0 ? 2 : 1) + 20, unsigned char);
    coupled_size = oac_encoder_init(NULL, st->Fs, 2, OAC_FORMAT_STANDARD, st->application);
    mono_size = oac_encoder_init(NULL, st->Fs, 1, OAC_FORMAT_STANDARD, st->application);

    ALLOC(bandSMR, 21*st->layout.nb_channels, celt_glog);
    if (st->mapping_type == MAPPING_TYPE_SURROUND && st->application != OAC_APPLICATION_RESTRICTED_SILK) {
        oaci_surround_analysis(celt_mode, pcm, bandSMR, mem, preemph_mem, frame_size, celt_mode->overlap,
        st->layout.nb_channels, Fs, copy_channel_in, st->arch);
    }

    /* Compute bitrate allocation between streams (this could be a lot better) */
    rate_sum = oaci_rate_allocation(st, bitrates, frame_size);

    if (!vbr) {
        if (st->bitrate_bps == OAC_AUTO) {
            max_data_bytes = IMIN(max_data_bytes, (oaci_bitrate_to_bits(rate_sum, Fs, frame_size) + 4)/8);
        } else if (st->bitrate_bps != OAC_BITRATE_MAX) {
            max_data_bytes = IMIN(max_data_bytes, IMAX(smallest_packet,
                (oaci_bitrate_to_bits(st->bitrate_bps, Fs, frame_size) + 4)/8));
        }
    }
    ptr = (char*)st + oaci_align(sizeof(OacMSEncoder));
    for (s = 0; s < st->layout.nb_streams; s++) {
        OacEncoder *enc;
        enc = (OacEncoder*)ptr;
        if (s < st->layout.nb_coupled_streams)
            ptr += oaci_align(coupled_size);
        else
            ptr += oaci_align(mono_size);
        oac_encoder_ctl(enc, OAC_SET_BITRATE(bitrates[s]));
        if (st->mapping_type == MAPPING_TYPE_SURROUND) {
            oac_int32 equiv_rate;
            equiv_rate = st->bitrate_bps;
            if (frame_size*50 < Fs)
                equiv_rate -= 60*(Fs/frame_size - 50)*st->layout.nb_channels;
            if (equiv_rate > 10000*st->layout.nb_channels)
                oac_encoder_ctl(enc, OAC_SET_BANDWIDTH(OAC_BANDWIDTH_FULLBAND));
            else if (equiv_rate > 7000*st->layout.nb_channels)
                oac_encoder_ctl(enc, OAC_SET_BANDWIDTH(OAC_BANDWIDTH_SUPERWIDEBAND));
            else if (equiv_rate > 5000*st->layout.nb_channels)
                oac_encoder_ctl(enc, OAC_SET_BANDWIDTH(OAC_BANDWIDTH_WIDEBAND));
            else
                oac_encoder_ctl(enc, OAC_SET_BANDWIDTH(OAC_BANDWIDTH_NARROWBAND));
            if (s < st->layout.nb_coupled_streams) {
                /* To preserve the spatial image, force stereo CELT on coupled streams */
                oac_encoder_ctl(enc, OAC_SET_FORCE_MODE(MODE_CELT_ONLY));
                oac_encoder_ctl(enc, OAC_SET_FORCE_CHANNELS(2));
            }
        } else if (st->mapping_type == MAPPING_TYPE_AMBISONICS) {
            oac_encoder_ctl(enc, OAC_SET_FORCE_MODE(MODE_CELT_ONLY));
        }
    }

    ptr = (char*)st + oaci_align(sizeof(OacMSEncoder));
    /* Counting ToC */
    tot_size = 0;
    for (s = 0; s < st->layout.nb_streams; s++) {
        OacEncoder *enc;
        int len;
        int curr_max;
        int c1, c2;
        int ret;

        oac_repacketizer_init(&rp);
        enc = (OacEncoder*)ptr;
        if (s < st->layout.nb_coupled_streams) {
            int i;
            int left, right;
            left = oaci_get_left_channel(&st->layout, s, -1);
            right = oaci_get_right_channel(&st->layout, s, -1);
            (*copy_channel_in)(buf, 2,
            pcm, st->layout.nb_channels, left, frame_size, user_data);
            (*copy_channel_in)(buf + 1, 2,
            pcm, st->layout.nb_channels, right, frame_size, user_data);
            ptr += oaci_align(coupled_size);
            if (st->mapping_type == MAPPING_TYPE_SURROUND && st->application != OAC_APPLICATION_RESTRICTED_SILK) {
                for (i = 0; i < 21; i++) {
                    bandLogE[i] = bandSMR[21*left + i];
                    bandLogE[21 + i] = bandSMR[21*right + i];
                }
            }
            c1 = left;
            c2 = right;
        } else {
            int i;
            int chan = oaci_get_mono_channel(&st->layout, s, -1);
            (*copy_channel_in)(buf, 1,
            pcm, st->layout.nb_channels, chan, frame_size, user_data);
            ptr += oaci_align(mono_size);
            if (st->mapping_type == MAPPING_TYPE_SURROUND && st->application != OAC_APPLICATION_RESTRICTED_SILK) {
                for (i = 0; i < 21; i++)
                    bandLogE[i] = bandSMR[21*chan + i];
            }
            c1 = chan;
            c2 = -1;
        }
        if (st->mapping_type == MAPPING_TYPE_SURROUND && st->application != OAC_APPLICATION_RESTRICTED_SILK)
            oac_encoder_ctl(enc, OAC_SET_ENERGY_MASK(bandLogE));
        /* number of bytes left (+Toc) */
        curr_max = max_data_bytes - tot_size;
        /* Reserve one byte for the last stream and two for the others */
        curr_max -= IMAX(0, 2*(st->layout.nb_streams - s - 1) - 1);
        /* Reserve an extra byte per remaining stream for the extended ToC of a
           multi-frame sub-packet (see smallest_packet above). */
        if (frame_size > Fs/50)
            curr_max -= st->layout.nb_streams - s - 1;
        curr_max = IMIN(curr_max, oaci_max_frame_bytes(frame_size, Fs, (s < st->layout.nb_coupled_streams) ? 2 : 1) + 20);
        /* Repacketizer will add one to three bytes for self-delimited frames */
        if (s != st->layout.nb_streams - 1) curr_max -= oaci_size_bytes(curr_max);
        if (!vbr && s == st->layout.nb_streams - 1)
            oac_encoder_ctl(enc, OAC_SET_BITRATE(oaci_bits_to_bitrate(curr_max*8, Fs, frame_size)));
        len = oac_encode_native(enc, buf, frame_size, tmp_data, curr_max, lsb_depth,
            pcm, analysis_frame_size, c1, c2, st->layout.nb_channels, oaci_downmix, float_api);
        if (len < 0) {
            RESTORE_STACK;
            return len;
        }
        /* We need to use the repacketizer to add the self-delimiting lengths
           while taking into account the fact that the encoder can now return
           more than one frame at a time (e.g. 60 ms CELT-only) */
        ret = oac_repacketizer_cat(&rp, tmp_data, len);
        /* If the oac_repacketizer_cat() fails, then something's seriously wrong
           with the encoder. */
        if (ret != OAC_OK) {
            RESTORE_STACK;
            return OAC_INTERNAL_ERROR;
        }
        len = oac_repacketizer_out_range_impl(&rp, 0, oac_repacketizer_get_nb_frames(&rp),
            data, max_data_bytes - tot_size, s != st->layout.nb_streams - 1, !vbr && s == st->layout.nb_streams - 1,
        NULL, 0);
        /* A negative length here would walk data backwards and underflow the
           caller's buffer on the next stream. The frame count comes from a ToC
           we produced ourselves and the budget was reserved above, so neither
           OAC_BAD_ARG nor OAC_BUFFER_TOO_SMALL should be reachable, but the
           cost of being sure is one branch. */
        if (len < 0) {
            RESTORE_STACK;
            return OAC_INTERNAL_ERROR;
        }
        data += len;
        tot_size += len;
    }
    /*printf("\n");*/
    RESTORE_STACK;
    return tot_size;
}

#if !defined(DISABLE_FLOAT_API)
static void oac_copy_channel_in_float(
    oac_res *dst,
    int dst_stride,
    const void *src,
    int src_stride,
    int src_channel,
    int frame_size,
    void *user_data) {
    const float *float_src;
    oac_int32 i;
    (void)user_data;
    float_src = (const float *)src;
    for (i = 0; i < frame_size; i++)
        dst[i*dst_stride] = FLOAT2RES(float_src[i*src_stride + src_channel]);
}
#endif

static void oac_copy_channel_in_short(
    oac_res *dst,
    int dst_stride,
    const void *src,
    int src_stride,
    int src_channel,
    int frame_size,
    void *user_data) {
    const oac_int16 *short_src;
    oac_int32 i;
    (void)user_data;
    short_src = (const oac_int16 *)src;
    for (i = 0; i < frame_size; i++)
        dst[i*dst_stride] = INT16TORES(short_src[i*src_stride + src_channel]);
}

static void oac_copy_channel_in_int24(
    oac_res *dst,
    int dst_stride,
    const void *src,
    int src_stride,
    int src_channel,
    int frame_size,
    void *user_data) {
    const oac_int32 *short_src;
    oac_int32 i;
    (void)user_data;
    short_src = (const oac_int32 *)src;
    for (i = 0; i < frame_size; i++)
        dst[i*dst_stride] = INT24TORES(short_src[i*src_stride + src_channel]);
}

int oac_multistream_encode(
    OacMSEncoder *st,
    const oac_int16 *pcm,
    int frame_size,
    unsigned char *data,
    oac_int32 max_data_bytes) {
    return oac_multistream_encode_native(st, oac_copy_channel_in_short,
      pcm, frame_size, data, max_data_bytes, 16, oaci_downmix_int, 0, NULL);
}

int oac_multistream_encode24(
    OacMSEncoder *st,
    const oac_int32 *pcm,
    int frame_size,
    unsigned char *data,
    oac_int32 max_data_bytes) {
    return oac_multistream_encode_native(st, oac_copy_channel_in_int24,
      pcm, frame_size, data, max_data_bytes, MAX_ENCODING_DEPTH, oaci_downmix_int24, 0, NULL);
}

#ifndef DISABLE_FLOAT_API
int oac_multistream_encode_float(
    OacMSEncoder *st,
    const float *pcm,
    int frame_size,
    unsigned char *data,
    oac_int32 max_data_bytes) {
    return oac_multistream_encode_native(st, oac_copy_channel_in_float,
      pcm, frame_size, data, max_data_bytes, MAX_ENCODING_DEPTH, oaci_downmix_float, 1, NULL);
}
#endif

int oac_multistream_encoder_ctl_va_list(OacMSEncoder *st, int request,
                                        va_list ap) {
    int coupled_size, mono_size;
    char *ptr;
    int ret = OAC_OK;

    coupled_size = oac_encoder_init(NULL, st->Fs, 2, OAC_FORMAT_STANDARD, st->application);
    mono_size = oac_encoder_init(NULL, st->Fs, 1, OAC_FORMAT_STANDARD, st->application);
    ptr = (char*)st + oaci_align(sizeof(OacMSEncoder));
    switch (request) {
        case OAC_SET_BITRATE_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value != OAC_AUTO && value != OAC_BITRATE_MAX) {
                if (value <= 0)
                    goto bad_arg;
                value = IMIN(CELT_MAX_BITRATE_PER_CHANNEL*st->layout.nb_channels, IMAX(500*st->layout.nb_channels, value));
            }
            st->bitrate_bps = value;
        }
        break;
        case OAC_GET_BITRATE_REQUEST:
        {
            int s;
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = 0;
            for (s = 0; s < st->layout.nb_streams; s++) {
                oac_int32 rate;
                OacEncoder *enc;
                enc = (OacEncoder*)ptr;
                if (s < st->layout.nb_coupled_streams)
                    ptr += oaci_align(coupled_size);
                else
                    ptr += oaci_align(mono_size);
                oac_encoder_ctl(enc, request, &rate);
                *value += rate;
            }
        }
        break;
        case OAC_GET_LSB_DEPTH_REQUEST:
        case OAC_GET_VBR_REQUEST:
        case OAC_GET_APPLICATION_REQUEST:
        case OAC_GET_BANDWIDTH_REQUEST:
        case OAC_GET_COMPLEXITY_REQUEST:
        case OAC_GET_PACKET_LOSS_PERC_REQUEST:
        case OAC_GET_DTX_REQUEST:
        case OAC_GET_VOICE_RATIO_REQUEST:
        case OAC_GET_VBR_CONSTRAINT_REQUEST:
        case OAC_GET_SIGNAL_REQUEST:
        case OAC_GET_LOOKAHEAD_REQUEST:
        case OAC_GET_SAMPLE_RATE_REQUEST:
        case OAC_GET_INBAND_FEC_REQUEST:
        case OAC_GET_FORCE_CHANNELS_REQUEST:
        case OAC_GET_PREDICTION_DISABLED_REQUEST:
        case OAC_GET_PHASE_INVERSION_DISABLED_REQUEST:
        {
            OacEncoder *enc;
            /* For int32* GET params, just query the first stream */
            oac_int32 *value = va_arg(ap, oac_int32*);
            enc = (OacEncoder*)ptr;
            ret = oac_encoder_ctl(enc, request, value);
        }
        break;
        case OAC_GET_FINAL_RANGE_REQUEST:
        {
            int s;
            oac_uint32 *value = va_arg(ap, oac_uint32*);
            oac_uint32 tmp;
            if (!value) {
                goto bad_arg;
            }
            *value = 0;
            for (s = 0; s < st->layout.nb_streams; s++) {
                OacEncoder *enc;
                enc = (OacEncoder*)ptr;
                if (s < st->layout.nb_coupled_streams)
                    ptr += oaci_align(coupled_size);
                else
                    ptr += oaci_align(mono_size);
                ret = oac_encoder_ctl(enc, request, &tmp);
                if (ret != OAC_OK) break;
                *value ^= tmp;
            }
        }
        break;
        case OAC_SET_LSB_DEPTH_REQUEST:
        case OAC_SET_COMPLEXITY_REQUEST:
        case OAC_SET_VBR_REQUEST:
        case OAC_SET_VBR_CONSTRAINT_REQUEST:
        case OAC_SET_MAX_BANDWIDTH_REQUEST:
        case OAC_SET_BANDWIDTH_REQUEST:
        case OAC_SET_SIGNAL_REQUEST:
        case OAC_SET_APPLICATION_REQUEST:
        case OAC_SET_INBAND_FEC_REQUEST:
        case OAC_SET_PACKET_LOSS_PERC_REQUEST:
        case OAC_SET_DTX_REQUEST:
        case OAC_SET_FORCE_MODE_REQUEST:
        case OAC_SET_FORCE_CHANNELS_REQUEST:
        case OAC_SET_PREDICTION_DISABLED_REQUEST:
        case OAC_SET_PHASE_INVERSION_DISABLED_REQUEST:
        {
            int s;
            /* This works for int32 params */
            oac_int32 value = va_arg(ap, oac_int32);
            /* See oac_multistream_encoder_init_impl(). */
            if (request == OAC_SET_APPLICATION_REQUEST && value == OAC_APPLICATION_LOSSLESS) {
                ret = OAC_BAD_ARG;
                break;
            }
            for (s = 0; s < st->layout.nb_streams; s++) {
                OacEncoder *enc;

                enc = (OacEncoder*)ptr;
                if (s < st->layout.nb_coupled_streams)
                    ptr += oaci_align(coupled_size);
                else
                    ptr += oaci_align(mono_size);
                ret = oac_encoder_ctl(enc, request, value);
                if (ret != OAC_OK)
                    break;
            }
        }
        break;
        case OAC_MULTISTREAM_GET_ENCODER_STATE_REQUEST:
        {
            int s;
            oac_int32 stream_id;
            OacEncoder **value;
            stream_id = va_arg(ap, oac_int32);
            if (stream_id < 0 || stream_id >= st->layout.nb_streams)
                goto bad_arg;
            value = va_arg(ap, OacEncoder**);
            if (!value) {
                goto bad_arg;
            }
            for (s = 0; s < stream_id; s++) {
                if (s < st->layout.nb_coupled_streams)
                    ptr += oaci_align(coupled_size);
                else
                    ptr += oaci_align(mono_size);
            }
            *value = (OacEncoder*)ptr;
        }
        break;
        case OAC_SET_EXPERT_FRAME_DURATION_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            st->variable_duration = value;
        }
        break;
        case OAC_GET_EXPERT_FRAME_DURATION_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->variable_duration;
        }
        break;
        case OAC_RESET_STATE:
        {
            int s;
            if (st->mapping_type == MAPPING_TYPE_SURROUND) {
                OAC_CLEAR(oaci_ms_get_preemph_mem(st), st->layout.nb_channels);
                OAC_CLEAR(oaci_ms_get_window_mem(st), st->layout.nb_channels*MAX_OVERLAP);
            }
            for (s = 0; s < st->layout.nb_streams; s++) {
                OacEncoder *enc;
                enc = (OacEncoder*)ptr;
                if (s < st->layout.nb_coupled_streams)
                    ptr += oaci_align(coupled_size);
                else
                    ptr += oaci_align(mono_size);
                ret = oac_encoder_ctl(enc, OAC_RESET_STATE);
                if (ret != OAC_OK)
                    break;
            }
        }
        break;
        default:
            ret = OAC_UNIMPLEMENTED;
            break;
    }
    return ret;
bad_arg:
    return OAC_BAD_ARG;
}

int oac_multistream_encoder_ctl(OacMSEncoder *st, int request, ...) {
    int ret;
    va_list ap;
    va_start(ap, request);
    ret = oac_multistream_encoder_ctl_va_list(st, request, ap);
    va_end(ap);
    return ret;
}

void oac_multistream_encoder_destroy(OacMSEncoder *st) {
    oac_free(st);
}
