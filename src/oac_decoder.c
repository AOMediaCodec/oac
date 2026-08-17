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

/* Copyright (c) 2010 Xiph.Org Foundation, Skype Limited
   Copyright (c) 2024 Arm Limited
   Written by Jean-Marc Valin and Koen Vos */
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

#ifndef OAC_BUILD
# error \
    "OAC_BUILD _MUST_ be defined to build Oac. This probably means you need other defines as well, as in a config.h. See the included build files for details."
#endif

#if defined(__GNUC__) && (__GNUC__ >= 2) && !defined(__OPTIMIZE__) && !defined(OAC_WILL_BE_SLOW)
# pragma message "You appear to be compiling without optimization, if so oac will be very slow."
#endif

#include <stdarg.h>
#include "celt.h"
#include "oac.h"
#include "entdec.h"
#include "modes.h"
#include "API.h"
#include "stack_alloc.h"
#include "float_cast.h"
#include "oac_private.h"
#include "olac.h"
#include "os_support.h"
#include "structs.h"
#include "define.h"
#include "mathops.h"
#include "cpu_support.h"

#ifdef ENABLE_DEEP_PLC
# include "dred_rdovae_dec_data.h"
# include "dred_rdovae_dec.h"
#endif

#ifdef ENABLE_OSCE
# include "osce.h"
#endif

struct OacDecoder {
    int celt_dec_offset;
    int silk_dec_offset;
    int olac_dec_offset;
    int channels;
    int format;
    oac_int32 Fs;           /** Sampling rate (at the API level) */
    silk_DecControlStruct DecControl;
    int decode_gain;
    int complexity;
    int ignore_extensions;
    int arch;
#ifdef ENABLE_DEEP_PLC
    LPCNetPLCState lpcnet;
#endif

    /* Everything beyond this point gets cleared on a reset */
#define OAC_DECODER_RESET_START stream_channels
    int stream_channels;

    int bandwidth;
    int mode;
    int prev_mode;
    /* prev_mode is MODE_CELT_ONLY after an OLAC frame; this says the CELT
       memories are stale and must be refreshed from OLAC's before CELT runs. */
    int prev_olac;
    int frame_size;
    int prev_redundancy;
    int last_packet_duration;
#ifndef FIXED_POINT
    oac_val16 softclip_mem[OAC_MAX_CHANNELS];
#endif

    oac_uint32 rangeFinal;
};

#if defined(ENABLE_HARDENING) || defined(ENABLE_ASSERTIONS)
static void validate_oac_decoder(OacDecoder *st) {
    celt_assert(st->channels >= 1 && st->channels <= OAC_MAX_CHANNELS);
# ifdef ENABLE_QEXT
    celt_assert(st->Fs == 96000 || st->Fs == 48000 || st->Fs == 24000 || st->Fs == 16000 || st->Fs == 12000
        || st->Fs == 8000);
# else
    celt_assert(st->Fs == 48000 || st->Fs == 24000 || st->Fs == 16000 || st->Fs == 12000 || st->Fs == 8000);
# endif
    celt_assert(st->DecControl.API_sampleRate == st->Fs);
    celt_assert(st->DecControl.internalSampleRate == 0 || st->DecControl.internalSampleRate == 16000
        || st->DecControl.internalSampleRate == 12000 || st->DecControl.internalSampleRate == 8000);
    celt_assert(st->DecControl.nChannelsAPI == st->channels);
    celt_assert(st->DecControl.nChannelsInternal == 0 || st->DecControl.nChannelsInternal == 1
        || st->DecControl.nChannelsInternal == 2);
    celt_assert(st->DecControl.payloadSize_ms == 0 || st->DecControl.payloadSize_ms == 10
        || st->DecControl.payloadSize_ms == 20 || st->DecControl.payloadSize_ms == 40
        || st->DecControl.payloadSize_ms == 60);
# ifdef OAC_ARCHMASK
    celt_assert(st->arch >= 0);
    celt_assert(st->arch <= OAC_ARCHMASK);
# endif
    celt_assert(st->stream_channels >= 1 && st->stream_channels <= OAC_MAX_CHANNELS);
}
# define VALIDATE_OAC_DECODER(st) validate_oac_decoder(st)
#else
# define VALIDATE_OAC_DECODER(st)
#endif

int oac_decoder_get_size(int channels, int format) {
    int silkDecSizeBytes, celtDecSizeBytes, olacDecSizeBytes;
    int ret;
    int skip_silk;
    if (!oaci_validate_format_channels(format, channels))
        return 0;
    /* SILK only ever codes one or two channels, so anything wider is CELT-only
       (enforced at parse time by oaci_validate_config()). */
    skip_silk = (channels > 2);
    if (!skip_silk) {
        ret = oaci_silk_Get_Decoder_Size( &silkDecSizeBytes );
        if (ret)
            return 0;
        silkDecSizeBytes = oaci_align(silkDecSizeBytes);
    } else {
        silkDecSizeBytes = 0;
    }
    celtDecSizeBytes = oaci_align(oaci_celt_decoder_get_size(channels));
    olacDecSizeBytes = oaci_align(sizeof(OlacDecoder));
    return oaci_align(sizeof(OacDecoder)) + silkDecSizeBytes + celtDecSizeBytes + olacDecSizeBytes;
}

int oac_decoder_init(OacDecoder *st, oac_int32 Fs, int channels, int format) {
    void *silk_dec;
    CELTDecoder *celt_dec;
    int ret, silkDecSizeBytes, celtDecSizeBytes;
    int skip_silk;

    if ((Fs != 48000 && Fs != 24000 && Fs != 16000 && Fs != 12000 && Fs != 8000
#ifdef ENABLE_QEXT
         && Fs != 96000
#endif
         )
        || !oaci_validate_format_channels(format, channels))
        return OAC_BAD_ARG;

    /* SILK only ever codes one or two channels, so anything wider is CELT-only
       (enforced at parse time by oaci_validate_config()). */
    skip_silk = (channels > 2);

    OAC_CLEAR((char*)st, oac_decoder_get_size(channels, format));
    if (!skip_silk) {
        /* Initialize SILK decoder */
        ret = oaci_silk_Get_Decoder_Size(&silkDecSizeBytes);
        if (ret)
            return OAC_INTERNAL_ERROR;
        silkDecSizeBytes = oaci_align(silkDecSizeBytes);
        st->silk_dec_offset = oaci_align(sizeof(OacDecoder));
        st->celt_dec_offset = st->silk_dec_offset + silkDecSizeBytes;
        silk_dec = (char*)st + st->silk_dec_offset;
    } else {
        /* No SILK for multi-channel ambisonics */
        silkDecSizeBytes = 0;
        st->silk_dec_offset = 0;
        st->celt_dec_offset = oaci_align(sizeof(OacDecoder));
        silk_dec = NULL;
    }
    celtDecSizeBytes = oaci_align(oaci_celt_decoder_get_size(channels));
    st->olac_dec_offset = st->celt_dec_offset + celtDecSizeBytes;
    celt_dec = (CELTDecoder*)((char*)st + st->celt_dec_offset);
    st->stream_channels = st->channels = channels;
    st->format = format;
    st->complexity = 0;

    st->Fs = Fs;
    st->DecControl.API_sampleRate = st->Fs;
    st->DecControl.nChannelsAPI      = st->channels;

    /* Reset SILK decoder (only for 1-2 channel modes) */
    if (!skip_silk) {
        ret = oaci_silk_InitDecoder( silk_dec );
        if (ret) return OAC_INTERNAL_ERROR;
    }

    /* Initialize CELT decoder */
    ret = oaci_celt_decoder_init(celt_dec, Fs, channels, st->format);
    if (ret != OAC_OK) return OAC_INTERNAL_ERROR;

    celt_decoder_ctl(celt_dec, CELT_SET_SIGNALLING(0));

    st->prev_mode = 0;
    st->frame_size = Fs/400;
#ifdef ENABLE_DEEP_PLC
    /* Not tied to SILK: oaci_celt_decode_lost() runs the neural PLC on
       CELT-only streams as well, and oaci_update_plc_state() takes the omni
       channel when there are more than two, so ambisonics and surround want it
       just as much. */
    oaci_lpcnet_plc_init( &st->lpcnet);
#endif
    st->arch = oac_select_arch();
    return OAC_OK;
}

OacDecoder *oac_decoder_create(oac_int32 Fs, int channels, int format, int *error) {
    int ret;
    OacDecoder *st;
    if ((Fs != 48000 && Fs != 24000 && Fs != 16000 && Fs != 12000 && Fs != 8000
#ifdef ENABLE_QEXT
         && Fs != 96000
#endif
         )
        || !oaci_validate_format_channels(format, channels)) {
        if (error)
            *error = OAC_BAD_ARG;
        return NULL;
    }
    st = (OacDecoder *)oac_alloc(oac_decoder_get_size(channels, format));
    if (st == NULL) {
        if (error)
            *error = OAC_ALLOC_FAIL;
        return NULL;
    }
    ret = oac_decoder_init(st, Fs, channels, format);
    if (error)
        *error = ret;
    if (ret != OAC_OK) {
        oac_free(st);
        st = NULL;
    }
    return st;
}

static void oaci_smooth_fade(const oac_res *in1, const oac_res *in2,
                        oac_res *out, int overlap, int channels,
                        const celt_coef *window, oac_int32 Fs) {
    int i, c;
    int inc = 48000/Fs;
    for (c = 0; c < channels; c++) {
        for (i = 0; i < overlap; i++) {
            celt_coef w = MULT_COEF(window[i*inc], window[i*inc]);
            out[i*channels + c] = ADD32(MULT_COEF_32(w, in2[i*channels + c]),
                                   MULT_COEF_32(COEF_ONE - w, in1[i*channels + c]));
        }
    }
}

/* Changes the channel count of the OLAC decoder's memories the way the CELT
   decoder's output changes with it: mono is duplicated, stereo is averaged. */
static void oaci_olac_set_channels(OlacDecoder *dec, int channels) {
    int i;
    if (dec->nb_channels == 1 && channels == 2) {
        dec->dmem[1] = dec->dmem[0];
        OAC_COPY(dec->untdac_mem[1], dec->untdac_mem[0], HALF_OVERLAP);
    } else if (dec->nb_channels == 2 && channels == 1) {
        dec->dmem[0] = OLAC_PSHR32_ovflw(OLAC_ADD32_ovflw(dec->dmem[0], dec->dmem[1]), 1);
        for (i = 0; i < HALF_OVERLAP; i++)
            dec->untdac_mem[0][i] = OLAC_PSHR32_ovflw(OLAC_ADD32_ovflw(dec->untdac_mem[0][i], dec->untdac_mem[1][i]), 1);
    }
    dec->nb_channels = channels;
}

/* Decodes an OLAC frame where oac_decode_frame() would otherwise decode a
   CELT frame. OLAC only runs at 48 kHz; until it gets a proper resampler, a
   decoder at another rate gets the nearest 48 kHz sample (samples are dropped
   below 48 kHz and repeated at 96 kHz). */
static int oaci_olac_decode_frame(OacDecoder *st, CELTDecoder *celt_dec, const unsigned char *data,
                                  oac_int32 len, oac_res *pcm, int frame_size) {
    OlacDecoder *olac_dec = (OlacDecoder*)((char*)st + st->olac_dec_offset);
    int olac_frame_size = frame_size*48000/st->Fs;
    int ret;
    int i, c;
    VARDECL(oac_int32, pcm_int32);
    SAVE_STACK;

    /* oaci_validate_config() rejects OLAC beyond stereo. */
    celt_assert(st->channels <= MAX_CHANNELS && st->stream_channels <= MAX_CHANNELS);
    ALLOC(pcm_int32, olac_frame_size*st->stream_channels, oac_int32);

    if (!st->prev_olac) {
        /* First OLAC frame since CELT last ran (or since a reset): continue
           from CELT's overlap and pre-emphasis memories, which are zero if
           CELT was just reset, so that the switch is seamless. Below 48 kHz
           CELT runs at 48 kHz internally and only decimates its output, so
           those memories are what OLAC needs; at 96 kHz they are not (twice
           the overlap, another de-emphasis filter), so until OLAC frames are
           properly resampled a 96 kHz decoder starts from silence instead. */
        olac_decoder_init(olac_dec, st->channels, st->Fs);
        if (st->Fs <= 48000) {
            celt_sig preemph[MAX_CHANNELS];
            celt_sig tdac[MAX_CHANNELS*HALF_OVERLAP];
            MUST_SUCCEED(celt_decoder_ctl(celt_dec, CELT_GET_PREEMPHASIS(preemph)));
            MUST_SUCCEED(celt_decoder_ctl(celt_dec, CELT_GET_TDAC_MEM(tdac)));
            oaci_celt_to_olac_mem(preemph, tdac, st->channels, olac_dec->dmem, &olac_dec->untdac_mem[0][0]);
        }
    }
    /* The stream may not have the decoder's channel count (as right above),
       and mono and stereo streams may follow each other. */
    if (olac_dec->nb_channels != st->stream_channels)
        oaci_olac_set_channels(olac_dec, st->stream_channels);
    ret = olac_decode(olac_dec, data, len, pcm_int32, olac_frame_size);
    if (ret != OAC_OK) {
        /* Corrupt packet: silence, and start afresh as after a reset. */
        olac_decoder_init(olac_dec, st->stream_channels, st->Fs);
        OAC_CLEAR(pcm, frame_size*st->channels);
        st->rangeFinal = 0;
        RESTORE_STACK;
        return ret;
    }
    if (st->channels == 1 && st->stream_channels == 2) {
        /* Stereo stream in a mono decoder: average, as CELT does. */
        for (i = 0; i < frame_size; i++) {
            const oac_int32 *in = pcm_int32 + 2*(i*olac_frame_size/frame_size);
            pcm[i] = INT24TORES(OLAC_PSHR32_ovflw(OLAC_ADD32_ovflw(in[0], in[1]), 1));
        }
    } else {
        /* Same channel count, or a mono stream duplicated in a stereo decoder. */
        for (c = 0; c < st->channels; c++) {
            const oac_int32 *in = pcm_int32 + IMIN(c, st->stream_channels - 1);
            for (i = 0; i < frame_size; i++)
                pcm[i*st->channels + c] = INT24TORES(in[st->stream_channels*(i*olac_frame_size/frame_size)]);
        }
    }
    st->rangeFinal = olac_dec->rng;
    RESTORE_STACK;
    return frame_size;
}

static int oac_decode_frame(OacDecoder *st, const unsigned char *data,
                            oac_int32 len, oac_res *pcm, int frame_size, int decode_fec) {
    void *silk_dec;
    CELTDecoder *celt_dec;
    int i, silk_ret = 0, celt_ret = 0;
    ec_dec dec;
    oac_int32 silk_frame_size;
    int pcm_transition_silk_size;
    VARDECL(oac_res, pcm_transition_silk);
    int pcm_transition_celt_size;
    VARDECL(oac_res, pcm_transition_celt);
    oac_res *pcm_transition = NULL;
    int redundant_audio_size;
    VARDECL(oac_res, redundant_audio);

    int audiosize;
    int mode;
    int olac;
    int bandwidth;
    int transition = 0;
    int start_band;
    int redundancy = 0;
    int redundancy_bytes = 0;
    int celt_to_silk = 0;
    int c;
    int F2_5, F5, F10, F20;
    const celt_coef *window;
    oac_uint32 redundant_rng = 0;
    int celt_accum;
    ALLOC_STACK;

    silk_dec = (char*)st + st->silk_dec_offset;
    celt_dec = (CELTDecoder*)((char*)st + st->celt_dec_offset);
    F20 = st->Fs/50;
    F10 = F20>>1;
    F5 = F10>>1;
    F2_5 = F5>>1;
    if (frame_size < F2_5) {
        RESTORE_STACK;
        return OAC_BUFFER_TOO_SMALL;
    }
    /* Limit frame_size to avoid excessive stack allocations. */
    frame_size = IMIN(frame_size, st->Fs/25*3);
    /* Payloads of 1 (2 including ToC) or 0 trigger the PLC/DTX */
    if (len <= 1) {
        data = NULL;
        /* In that case, don't conceal more than what the ToC says */
        frame_size = IMIN(frame_size, st->frame_size);
    }
    if (data != NULL) {
        audiosize = st->frame_size;
        mode = st->mode;
        bandwidth = st->bandwidth;
        oaci_ec_dec_init(&dec, (unsigned char*)data, len);
    } else {
        audiosize = frame_size;
        /* Run PLC using last used mode (CELT if we ended with CELT redundancy) */
        mode = st->prev_redundancy ? MODE_CELT_ONLY : st->prev_mode;
        bandwidth = 0;

        if (mode == 0) {
            /* If we haven't got any packet yet, all we can do is return zeros */
            for (i = 0; i < audiosize*st->channels; i++)
                pcm[i] = 0;
            RESTORE_STACK;
            return audiosize;
        }

        /* Avoids trying to run the PLC on sizes other than 2.5 (CELT), 5 (CELT),
           10, or 20 (e.g. 12.5 or 30 ms). */
        if (audiosize > F20) {
            do {
                int ret = oac_decode_frame(st, NULL, 0, pcm, IMIN(audiosize, F20), 0);
                if (ret < 0) {
                    RESTORE_STACK;
                    return ret;
                }
                pcm += ret*st->channels;
                audiosize -= ret;
            } while (audiosize > 0);
            RESTORE_STACK;
            return frame_size;
        } else if (audiosize < F20) {
            if (audiosize > F10)
                audiosize = F10;
            else if (mode != MODE_SILK_ONLY && audiosize > F5 && audiosize < F10)
                audiosize = F5;
        }
    }
    /* An OLAC frame takes the place of a CELT frame and is treated as one by
       all the mode transition logic below; only the actual decoding differs. */
    olac = mode == MODE_OLAC;
    if (olac)
        mode = MODE_CELT_ONLY;

    /* In fixed-point, we can tell CELT to do the accumulation on top of the
       SILK PCM buffer. This saves some stack space. */
    celt_accum = (mode != MODE_CELT_ONLY);

    pcm_transition_silk_size = ALLOC_NONE;
    pcm_transition_celt_size = ALLOC_NONE;
    if (data != NULL && st->prev_mode > 0 && (
            (mode == MODE_CELT_ONLY && st->prev_mode != MODE_CELT_ONLY && !st->prev_redundancy)
            || (mode != MODE_CELT_ONLY && st->prev_mode == MODE_CELT_ONLY))
        ) {
        transition = 1;
        /* Decide where to allocate the stack memory for pcm_transition */
        if (mode == MODE_CELT_ONLY)
            pcm_transition_celt_size = F5*st->channels;
        else
            pcm_transition_silk_size = F5*st->channels;
    }
    ALLOC(pcm_transition_celt, pcm_transition_celt_size, oac_res);
    if (transition && mode == MODE_CELT_ONLY) {
        pcm_transition = pcm_transition_celt;
        oac_decode_frame(st, NULL, 0, pcm_transition, IMIN(F5, audiosize), 0);
    }
    if (audiosize > frame_size) {
        /*fprintf(stderr, "PCM buffer too small: %d vs %d (mode = %d)\n", audiosize, frame_size, mode);*/
        RESTORE_STACK;
        return OAC_BAD_ARG;
    } else {
        frame_size = audiosize;
    }

    if (st->prev_olac && !olac) {
        /* Going from OLAC to CELT is a CELT reset, here and in the encoder:
           nothing CELT remembers from before the OLAC frames (band energies,
           post-filter history) is used again. */
        MUST_SUCCEED(celt_decoder_ctl(celt_dec, OAC_RESET_STATE));
        if (st->Fs <= 48000) {
            /* Resume CELT (or its PLC) from where OLAC left off (a 96 kHz decoder
               cannot yet, see oaci_olac_decode_frame()). */
            OlacDecoder *olac_dec = (OlacDecoder*)((char*)st + st->olac_dec_offset);
            celt_sig preemph[MAX_CHANNELS];
            celt_sig tdac[MAX_CHANNELS*HALF_OVERLAP];
            oaci_olac_set_channels(olac_dec, st->channels);
            oaci_olac_to_celt_mem(olac_dec->dmem, &olac_dec->untdac_mem[0][0], st->channels, olac_dec->last_ctz,
                                  preemph, tdac);
            MUST_SUCCEED(celt_decoder_ctl(celt_dec, CELT_SET_PREEMPHASIS(preemph)));
            MUST_SUCCEED(celt_decoder_ctl(celt_dec, CELT_SET_TDAC_MEM(tdac)));
        }
    }

    /* SILK processing */
    if (mode != MODE_CELT_ONLY) {
        int lost_flag, decoded_samples;
        oac_res *pcm_ptr;
        int pcm_too_small;
        int pcm_silk_size = ALLOC_NONE;
        VARDECL(oac_res, pcm_silk);
        pcm_too_small = (frame_size < F10);
        if (pcm_too_small)
            pcm_silk_size = F10*st->channels;
        ALLOC(pcm_silk, pcm_silk_size, oac_res);
        if (pcm_too_small)
            pcm_ptr = pcm_silk;
        else
            pcm_ptr = pcm;

        if (st->prev_mode == MODE_CELT_ONLY)
            oaci_silk_ResetDecoder( silk_dec );

        /* The SILK PLC cannot produce frames of less than 10 ms */
        st->DecControl.payloadSize_ms = IMAX(10, 1000*audiosize/st->Fs);

        if (data != NULL) {
            st->DecControl.nChannelsInternal = st->stream_channels;
            if (mode == MODE_SILK_ONLY) {
                if (bandwidth == OAC_BANDWIDTH_NARROWBAND) {
                    st->DecControl.internalSampleRate = 8000;
                } else if (bandwidth == OAC_BANDWIDTH_MEDIUMBAND) {
                    st->DecControl.internalSampleRate = 12000;
                } else if (bandwidth == OAC_BANDWIDTH_WIDEBAND) {
                    st->DecControl.internalSampleRate = 16000;
                } else {
                    st->DecControl.internalSampleRate = 16000;
                    celt_assert( 0 );
                }
            } else {
                /* Hybrid mode */
                st->DecControl.internalSampleRate = 16000;
            }
        }
        st->DecControl.enable_deep_plc = st->complexity >= 5;
#ifdef ENABLE_OSCE
        st->DecControl.osce_method = OSCE_METHOD_NONE;
# ifndef DISABLE_LACE
        if (st->complexity >= 6) {
            st->DecControl.osce_method = OSCE_METHOD_LACE;
        }
# endif
# ifndef DISABLE_NOLACE
        if (st->complexity >= 7) {
            st->DecControl.osce_method = OSCE_METHOD_NOLACE;
        }
# endif
# ifdef ENABLE_OSCE_BWE
        if (st->complexity >= 4 && st->DecControl.enable_osce_bwe
            && st->Fs == 48000 && st->DecControl.internalSampleRate == 16000
            && ((mode == MODE_SILK_ONLY) || (data == NULL))) {
            /* request WB -> FB signal extension */
            st->DecControl.osce_extended_mode = OSCE_MODE_SILK_BBWE;
        } else {
            /* at this point, mode can only be MODE_SILK_ONLY or MODE_HYBRID */
            st->DecControl.osce_extended_mode = mode == MODE_SILK_ONLY ? OSCE_MODE_SILK_ONLY : OSCE_MODE_HYBRID;
        }
        if (st->prev_mode == MODE_CELT_ONLY) {
            /* Update extended mode for CELT->SILK transition */
            st->DecControl.prev_osce_extended_mode = OSCE_MODE_CELT_ONLY;
        }
# endif
#endif

        lost_flag = data == NULL ? 1 : 2*!!decode_fec;
        decoded_samples = 0;
        do {
            /* Call SILK decoder */
            int first_frame = decoded_samples == 0;
            silk_ret = oaci_silk_Decode( silk_dec, &st->DecControl,
                                lost_flag, first_frame, &dec, pcm_ptr, &silk_frame_size,
#ifdef ENABLE_DEEP_PLC
                                &st->lpcnet,
#endif
                                st->arch );
            if (silk_ret) {
                if (lost_flag) {
                    /* PLC failure should not be fatal. Only fill what is left of
                       the frame since pcm_ptr has already been advanced. */
                    silk_frame_size = frame_size - decoded_samples;
                    for (i = 0; i < silk_frame_size*st->channels; i++)
                        pcm_ptr[i] = 0;
                } else {
                    RESTORE_STACK;
                    return OAC_INTERNAL_ERROR;
                }
            }
            pcm_ptr += silk_frame_size*st->channels;
            decoded_samples += silk_frame_size;
        } while (decoded_samples < frame_size);
        if (pcm_too_small) {
            OAC_COPY(pcm, pcm_silk, frame_size*st->channels);
        }
    }
#ifdef ENABLE_OSCE_BWE
    else {
        /* CELT-only frames never enter the SILK section above, so the extended
           mode would otherwise retain a stale value (e.g. OSCE_MODE_SILK_BBWE
           from a preceding WB SILK frame), which incorrectly skips the CELT
           decode below and desyncs the range decoder. */
        st->DecControl.osce_extended_mode = OSCE_MODE_CELT_ONLY;
    }
#endif

    start_band = 0;
    if (!decode_fec && mode != MODE_CELT_ONLY && data != NULL
        && oaci_ec_tell(&dec) + 17 + 20*(mode == MODE_HYBRID) <= 8*len) {
        /* Check if we have a redundant 0-8 kHz band */
        if (mode == MODE_HYBRID)
            redundancy = oaci_ec_dec_bit_logp(&dec, 12);
        else
            redundancy = 1;
        if (redundancy) {
            celt_to_silk = oaci_ec_dec_bit_logp(&dec, 1);
            /* redundancy_bytes will be at least two, in the non-hybrid
               case due to the oaci_ec_tell() check above */
            redundancy_bytes = mode == MODE_HYBRID ?
                               (oac_int32)oaci_ec_dec_uint(&dec, 256) + 2 :
                               len - ((oaci_ec_tell(&dec) + 7)>>3);
            len -= redundancy_bytes;
            /* This is a sanity check. It should never happen for a valid
               packet, so the exact behaviour is not normative. */
            if (len*8 < oaci_ec_tell(&dec)) {
                len = 0;
                redundancy_bytes = 0;
                redundancy = 0;
            }
            /* Shrink decoder because of raw bits */
            dec.storage -= redundancy_bytes;
        }
    }
    if (mode != MODE_CELT_ONLY)
        start_band = 17;

    if (redundancy) {
        transition = 0;
        pcm_transition_silk_size = ALLOC_NONE;
    }

    ALLOC(pcm_transition_silk, pcm_transition_silk_size, oac_res);

    if (transition && mode != MODE_CELT_ONLY) {
        pcm_transition = pcm_transition_silk;
        oac_decode_frame(st, NULL, 0, pcm_transition, IMIN(F5, audiosize), 0);
    }


    if (bandwidth) {
        int endband = 21;

        switch (bandwidth) {
            case OAC_BANDWIDTH_NARROWBAND:
                endband = 13;
                break;
            case OAC_BANDWIDTH_MEDIUMBAND:
            case OAC_BANDWIDTH_WIDEBAND:
                endband = 17;
                break;
            case OAC_BANDWIDTH_SUPERWIDEBAND:
                endband = 19;
                break;
            case OAC_BANDWIDTH_FULLBAND:
                endband = 21;
                break;
            default:
                celt_assert(0);
                break;
        }
        MUST_SUCCEED(celt_decoder_ctl(celt_dec, CELT_SET_END_BAND(endband)));
    }
    MUST_SUCCEED(celt_decoder_ctl(celt_dec, CELT_SET_CHANNELS(st->stream_channels)));

    /* Only allocation memory for redundancy if/when needed */
    redundant_audio_size = redundancy ? F5*st->channels : ALLOC_NONE;
    ALLOC(redundant_audio, redundant_audio_size, oac_res);

    /* 5 ms redundant frame for CELT->SILK*/
    if (redundancy && celt_to_silk) {
        /* If the previous frame did not use CELT (the first redundancy frame in
           a transition from SILK may have been lost) then the CELT decoder is
           stale at this point and the redundancy audio is not useful, however
           the final range is still needed (for testing), so the redundancy is
           always decoded but the decoded audio may not be used */
        MUST_SUCCEED(celt_decoder_ctl(celt_dec, CELT_SET_START_BAND(0)));
        oaci_celt_decode_with_ec(celt_dec, data + len, redundancy_bytes,
                          redundant_audio, F5, NULL, 0);
        MUST_SUCCEED(celt_decoder_ctl(celt_dec, OAC_GET_FINAL_RANGE(&redundant_rng)));
    }

    /* MUST be after PLC */
    MUST_SUCCEED(celt_decoder_ctl(celt_dec, CELT_SET_START_BAND(start_band)));

#ifdef ENABLE_OSCE_BWE
    if (mode != MODE_SILK_ONLY && st->DecControl.osce_extended_mode != OSCE_MODE_SILK_BBWE)
#else
    if (mode != MODE_SILK_ONLY)
#endif
    {
        int celt_frame_size = IMIN(F20, frame_size);
        /* Make sure to discard any previous CELT state */
        if (mode != st->prev_mode && st->prev_mode > 0 && !st->prev_redundancy)
            MUST_SUCCEED(celt_decoder_ctl(celt_dec, OAC_RESET_STATE));
        /* Decode CELT (or OLAC in its place) */
        if (olac) {
            celt_ret = oaci_olac_decode_frame(st, celt_dec, data, len, pcm, celt_frame_size);
            /* A rejected packet comes out as silence: nothing to cross-fade into. */
            if (celt_ret < 0)
                transition = 0;
        } else {
            celt_ret = oaci_celt_decode_with_ec_dred(celt_dec, decode_fec ? NULL : data,
                                         len, pcm, celt_frame_size, &dec, celt_accum
#ifdef ENABLE_DEEP_PLC
                , &st->lpcnet
#endif
                );
            celt_decoder_ctl(celt_dec, OAC_GET_FINAL_RANGE(&st->rangeFinal));
        }
    } else {
        unsigned char silence[2] = {0xFF, 0xFF};
        if (!celt_accum) {
            for (i = 0; i < frame_size*st->channels; i++)
                pcm[i] = 0;
        }
        /* For hybrid -> SILK transitions, we let the CELT MDCT
           do a fade-out by decoding a silence frame */
        if (st->prev_mode == MODE_HYBRID && !(redundancy && celt_to_silk && st->prev_redundancy)) {
            MUST_SUCCEED(celt_decoder_ctl(celt_dec, CELT_SET_START_BAND(0)));
            oaci_celt_decode_with_ec(celt_dec, silence, 2, pcm, F2_5, NULL, celt_accum);
        }
        /* The range decoder is not initialised when concealing (data == NULL). */
        st->rangeFinal = data != NULL ? dec.rng : 0;
    }

    {
        const CELTMode *celt_mode;
        MUST_SUCCEED(celt_decoder_ctl(celt_dec, CELT_GET_MODE(&celt_mode)));
        window = celt_mode->window;
    }

    /* 5 ms redundant frame for SILK->CELT */
    if (redundancy && !celt_to_silk) {
        MUST_SUCCEED(celt_decoder_ctl(celt_dec, OAC_RESET_STATE));
        MUST_SUCCEED(celt_decoder_ctl(celt_dec, CELT_SET_START_BAND(0)));

        oaci_celt_decode_with_ec(celt_dec, data + len, redundancy_bytes, redundant_audio, F5, NULL, 0);
        MUST_SUCCEED(celt_decoder_ctl(celt_dec, OAC_GET_FINAL_RANGE(&redundant_rng)));
        oaci_smooth_fade(pcm + st->channels*(frame_size - F2_5), redundant_audio + st->channels*F2_5,
                  pcm + st->channels*(frame_size - F2_5), F2_5, st->channels, window, st->Fs);
    }
    /* 5ms redundant frame for CELT->SILK; ignore if the previous frame did not
       use CELT (the first redundancy frame in a transition from SILK may have
       been lost) */
    if (redundancy && celt_to_silk && (st->prev_mode != MODE_SILK_ONLY || st->prev_redundancy)) {
        for (c = 0; c < st->channels; c++) {
            for (i = 0; i < F2_5; i++)
                pcm[st->channels*i + c] = redundant_audio[st->channels*i + c];
        }
        oaci_smooth_fade(redundant_audio + st->channels*F2_5, pcm + st->channels*F2_5,
                  pcm + st->channels*F2_5, F2_5, st->channels, window, st->Fs);
    }
    if (transition) {
        if (audiosize >= F5) {
            for (i = 0; i < st->channels*F2_5; i++)
                pcm[i] = pcm_transition[i];
            oaci_smooth_fade(pcm_transition + st->channels*F2_5, pcm + st->channels*F2_5,
                     pcm + st->channels*F2_5, F2_5,
                     st->channels, window, st->Fs);
        } else {
            /* Not enough time to do a clean transition, but we do it anyway
               This will not preserve amplitude perfectly and may introduce
               a bit of temporal aliasing, but it shouldn't be too bad and
               that's pretty much the best we can do. In any case, generating this
               transition it pretty silly in the first place */
            oaci_smooth_fade(pcm_transition, pcm,
                     pcm, F2_5,
                     st->channels, window, st->Fs);
        }
    }

    if (st->decode_gain) {
        oac_val32 gain;
        gain = oaci_celt_exp2(MULT16_16_P15(QCONST16(6.48814081e-4f, 25), st->decode_gain));
        for (i = 0; i < frame_size*st->channels; i++) {
            oac_val32 x;
            x = MULT32_32_Q16(pcm[i], gain);
            /* Same headroom as the rest of the fixed-point pipeline. */
            pcm[i] = SATURATE(x, SIG_SAT>>(SIG_SHIFT - RES_SHIFT));
        }
    }

    if (len <= 1)
        st->rangeFinal = 0;
    else
        st->rangeFinal ^= redundant_rng;

    st->prev_mode = mode;
    st->prev_olac = olac;
    st->prev_redundancy = redundancy && !celt_to_silk;

    if (celt_ret >= 0) {
        if (OAC_CHECK_ARRAY(pcm, audiosize*st->channels))
            OAC_PRINT_INT(audiosize);
    }

    RESTORE_STACK;
    return celt_ret < 0 ? celt_ret : audiosize;

}

int oac_decode_native(OacDecoder *st, const unsigned char *data,
                      oac_int32 len, oac_res *pcm, int frame_size, int decode_fec,
                      int self_delimited, oac_int32 *packet_offset, int soft_clip, const OacDRED *dred,
                      oac_int32 dred_offset) {
    int i, nb_samples;
    int count, offset;
    unsigned char toc;
    int packet_frame_size, packet_bandwidth, packet_mode, packet_stream_channels;
    int packet_format;
    int toc_ret;
    /* 48 x 2.5 ms = 120 ms */
    oac_int32 size[OAC_MAX_FRAMES_PER_PACKET];
    const unsigned char *padding;
    oac_int32 padding_len;
    OacExtensionIterator iter;
    VALIDATE_OAC_DECODER(st);
    if (decode_fec < 0 || decode_fec > 1)
        return OAC_BAD_ARG;
    /* For FEC/PLC, frame_size has to be to have a multiple of 2.5 ms */
    if ((decode_fec || len == 0 || data == NULL) && frame_size%(st->Fs/400) != 0)
        return OAC_BAD_ARG;
#ifdef ENABLE_DRED
    if (dred != NULL && dred->process_stage != 2)
        return OAC_BAD_ARG;
    if (dred != NULL && dred->process_stage == 2) {
        int F10;
        int features_per_frame;
        int needed_feature_frames;
        int init_frames;
        oaci_lpcnet_plc_fec_clear(&st->lpcnet);
        F10 = st->Fs/100;
        /* if blend==0, the last PLC call was "update" and we need to feed two extra 10-ms frames. */
        init_frames = (st->lpcnet.blend == 0) ? 2 : 0;
        features_per_frame = IMAX(1, frame_size/F10);
        needed_feature_frames = init_frames + features_per_frame;
        for (i = 0; i < needed_feature_frames; i++) {
            int feature_offset;
            /* We floor instead of rounding because 5-ms overlap compensates for the missing 0.5 rounding offset. */
            feature_offset = init_frames - i - 2 + (int)floor(((float)dred_offset + dred->dred_offset*F10/4)/F10);
            if (feature_offset <= 4*dred->nb_latents - 1 && feature_offset >= 0) {
                oaci_lpcnet_plc_fec_add(&st->lpcnet, dred->fec_features + feature_offset*DRED_NUM_FEATURES);
            } else {
                if (feature_offset >= 0) oaci_lpcnet_plc_fec_add(&st->lpcnet, NULL);
            }

        }
    }
#else
    (void)dred;
    (void)dred_offset;
#endif
    if (len == 0 || data == NULL) {
        int pcm_count = 0;
        do {
            int ret;
            ret = oac_decode_frame(st, NULL, 0, pcm + pcm_count*st->channels, frame_size - pcm_count, 0);
            if (ret < 0)
                return ret;
            pcm_count += ret;
        } while (pcm_count < frame_size);
        celt_assert(pcm_count == frame_size);
        if (OAC_CHECK_ARRAY(pcm, pcm_count*st->channels))
            OAC_PRINT_INT(pcm_count);
        st->last_packet_duration = pcm_count;
        return pcm_count;
    } else if (len < 0)
        return OAC_BAD_ARG;

    /* One validated pass over the ToC header; the rest come from the main ToC
       byte alone, which that pass has already vetted. */
    toc_ret = oaci_packet_parse_toc(data, len, &packet_format,
                                    &packet_stream_channels, NULL, NULL);
    if (toc_ret != OAC_OK)
        return toc_ret;
    packet_mode = oaci_toc_mode(data[0]);
    packet_bandwidth = oaci_toc_bandwidth(data[0]);
    packet_frame_size = oaci_toc_samples_per_frame(data[0], st->Fs);
    /* The ToC describes what the packet contains; st->channels is what we
       output. Mono/stereo up/downmixing is allowed, as in Opus. Beyond stereo
       there is no defined conversion, neither between surround layouts nor
       between ambisonics orders, so require an exact match. */
    if (packet_format != st->format)
        return OAC_INVALID_PACKET;
    if (st->format == OAC_FORMAT_STANDARD && packet_stream_channels <= 2
        && st->channels <= 2) {
        /* Mono/stereo, either way around. */
    } else if (packet_stream_channels != st->channels)
        return OAC_INVALID_PACKET;

    count = oac_packet_parse_impl(data, len, self_delimited, &toc, NULL,
                                  size, &offset, packet_offset, &padding, &padding_len);
    if (st->ignore_extensions) {
        padding = NULL;
        padding_len = 0;
    }
    if (count < 0)
        return count;
    oac_extension_iterator_init(&iter, padding, padding_len, count);

    data += offset;

    if (decode_fec) {
        int duration_copy;
        int ret;
        /* If no FEC can be present, run the PLC (recursive call) */
        if (frame_size < packet_frame_size || packet_mode == MODE_CELT_ONLY || packet_mode == MODE_OLAC
            || st->mode == MODE_CELT_ONLY || st->mode == MODE_OLAC)
            return oac_decode_native(st, NULL, 0, pcm, frame_size, 0, 0, NULL, soft_clip, NULL, 0);
        /* Otherwise, run the PLC on everything except the size for which we might have FEC */
        duration_copy = st->last_packet_duration;
        if (frame_size - packet_frame_size != 0) {
            ret = oac_decode_native(st, NULL, 0, pcm, frame_size - packet_frame_size, 0, 0, NULL, soft_clip, NULL, 0);
            if (ret < 0) {
                st->last_packet_duration = duration_copy;
                return ret;
            }
            celt_assert(ret == frame_size - packet_frame_size);
        }
        /* Complete with FEC */
        st->mode = packet_mode;
        st->bandwidth = packet_bandwidth;
        st->frame_size = packet_frame_size;
        /* FEC is SILK-only, so we should never reach here with ambisonics (which forces CELT-only) */
        celt_assert(st->format != OAC_FORMAT_AMBISONICS);
        st->stream_channels = packet_stream_channels;
        ret = oac_decode_frame(st, data, size[0], pcm + st->channels*(frame_size - packet_frame_size),
            packet_frame_size, 1);
        if (ret < 0)
            return ret;
        else {
            if (OAC_CHECK_ARRAY(pcm, frame_size*st->channels))
                OAC_PRINT_INT(frame_size);
            st->last_packet_duration = frame_size;
            return frame_size;
        }
    }

    if (count*packet_frame_size > frame_size)
        return OAC_BUFFER_TOO_SMALL;

    /* Update the state as the last step to avoid updating it on an invalid packet */
    st->mode = packet_mode;
    st->bandwidth = packet_bandwidth;
    st->frame_size = packet_frame_size;
    /* The ToC channel count was checked against the decoder's above, so for
       ambisonics this is st->channels and for standard it is 1 or 2. */
    st->stream_channels = packet_stream_channels;

    nb_samples = 0;
    for (i = 0; i < count; i++) {
        int ret;
        ret = oac_decode_frame(st, data, size[i], pcm + nb_samples*st->channels, frame_size - nb_samples, 0);
        if (ret < 0)
            return ret;
        celt_assert(ret == packet_frame_size);
        data += size[i];
        nb_samples += ret;
    }
    st->last_packet_duration = nb_samples;
    if (OAC_CHECK_ARRAY(pcm, nb_samples*st->channels))
        OAC_PRINT_INT(nb_samples);
#ifndef FIXED_POINT
    if (soft_clip)
        oac_pcm_soft_clip_impl(pcm, nb_samples, st->channels, st->softclip_mem, st->arch);
    else
        st->softclip_mem[0] = st->softclip_mem[1] = 0;
#endif
    return nb_samples;
}

#ifdef FIXED_POINT
# define OPTIONAL_CLIP 0
#else
# define OPTIONAL_CLIP 1
#endif

int oac_decode(OacDecoder *st, const unsigned char *data,
               oac_int32 len, oac_int16 *pcm, int frame_size, int decode_fec) {
    VARDECL(oac_res, out);
    int ret;
    int nb_samples;
    ALLOC_STACK;

    if (frame_size <= 0) {
        RESTORE_STACK;
        return OAC_BAD_ARG;
    }
    if (data != NULL && len > 0 && !decode_fec) {
        nb_samples = oac_decoder_get_nb_samples(st, data, len);
        if (nb_samples > 0)
            frame_size = IMIN(frame_size, nb_samples);
        else
            return OAC_INVALID_PACKET;
    }
    celt_assert(st->channels >= 1 && st->channels <= OAC_MAX_CHANNELS);
    ALLOC(out, frame_size*st->channels, oac_res);

    ret = oac_decode_native(st, data, len, out, frame_size, decode_fec, 0, NULL, OPTIONAL_CLIP, NULL, 0);
    if (ret > 0) {
#if defined(FIXED_POINT)
        int i;
        for (i = 0; i < ret*st->channels; i++)
            pcm[i] = RES2INT16(out[i]);
#else
        oaci_celt_float2int16(out, pcm, ret*st->channels, st->arch);
#endif
    }
    RESTORE_STACK;
    return ret;
}

#if defined(FIXED_POINT)
int oac_decode24(OacDecoder *st, const unsigned char *data,
                 oac_int32 len, oac_int32 *pcm, int frame_size, int decode_fec) {
    if (frame_size <= 0)
        return OAC_BAD_ARG;
    return oac_decode_native(st, data, len, pcm, frame_size, decode_fec, 0, NULL, 0, NULL, 0);
}
#else
int oac_decode24(OacDecoder *st, const unsigned char *data,
                 oac_int32 len, oac_int32 *pcm, int frame_size, int decode_fec) {
    VARDECL(oac_res, out);
    int ret, i;
    int nb_samples;
    ALLOC_STACK;

    if (frame_size <= 0) {
        RESTORE_STACK;
        return OAC_BAD_ARG;
    }
    if (data != NULL && len > 0 && !decode_fec) {
        nb_samples = oac_decoder_get_nb_samples(st, data, len);
        if (nb_samples > 0)
            frame_size = IMIN(frame_size, nb_samples);
        else
            return OAC_INVALID_PACKET;
    }
    celt_assert(st->channels >= 1 && st->channels <= OAC_MAX_CHANNELS);
    ALLOC(out, frame_size*st->channels, oac_res);

    ret = oac_decode_native(st, data, len, out, frame_size, decode_fec, 0, NULL, 0, NULL, 0);
    if (ret > 0) {
        nb_samples = ret*st->channels;
        for (i = 0; i < nb_samples; i++)
            pcm[i] = RES2INT24(out[i]);
    }
    RESTORE_STACK;
    return ret;
}
#endif


#ifndef DISABLE_FLOAT_API

# if !defined(FIXED_POINT)
int oac_decode_float(OacDecoder *st, const unsigned char *data,
                     oac_int32 len, oac_val16 *pcm, int frame_size, int decode_fec) {
    if (frame_size <= 0)
        return OAC_BAD_ARG;
    return oac_decode_native(st, data, len, pcm, frame_size, decode_fec, 0, NULL, 0, NULL, 0);
}
# else
int oac_decode_float(OacDecoder *st, const unsigned char *data,
                     oac_int32 len, float *pcm, int frame_size, int decode_fec) {
    VARDECL(oac_res, out);
    int ret, i;
    int nb_samples;
    ALLOC_STACK;

    if (frame_size <= 0) {
        RESTORE_STACK;
        return OAC_BAD_ARG;
    }
    if (data != NULL && len > 0 && !decode_fec) {
        nb_samples = oac_decoder_get_nb_samples(st, data, len);
        if (nb_samples > 0)
            frame_size = IMIN(frame_size, nb_samples);
        else
            return OAC_INVALID_PACKET;
    }
    celt_assert(st->channels >= 1 && st->channels <= OAC_MAX_CHANNELS);
    ALLOC(out, frame_size*st->channels, oac_res);

    ret = oac_decode_native(st, data, len, out, frame_size, decode_fec, 0, NULL, 0, NULL, 0);
    if (ret > 0) {
        for (i = 0; i < ret*st->channels; i++)
            pcm[i] = RES2FLOAT(out[i]);
    }
    RESTORE_STACK;
    return ret;
}
# endif

#endif


int oac_decoder_ctl(OacDecoder *st, int request, ...) {
    int ret = OAC_OK;
    va_list ap;
    void *silk_dec;
    CELTDecoder *celt_dec;

    silk_dec = (char*)st + st->silk_dec_offset;
    celt_dec = (CELTDecoder*)((char*)st + st->celt_dec_offset);


    va_start(ap, request);

    switch (request) {
        case OAC_GET_BANDWIDTH_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->bandwidth;
        }
        break;
        case OAC_SET_COMPLEXITY_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value < 0 || value > 10) {
                goto bad_arg;
            }
            st->complexity = value;
            celt_decoder_ctl(celt_dec, OAC_SET_COMPLEXITY(value));
        }
        break;
        case OAC_GET_COMPLEXITY_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->complexity;
        }
        break;
#ifdef ENABLE_OSCE_BWE
        case OAC_SET_OSCE_BWE_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value < 0 || value > 1) {
                goto bad_arg;
            }
            st->DecControl.enable_osce_bwe = value;

        }
        break;
        case OAC_GET_OSCE_BWE_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->DecControl.enable_osce_bwe;
        }
        break;
#endif
        case OAC_GET_FINAL_RANGE_REQUEST:
        {
            oac_uint32 *value = va_arg(ap, oac_uint32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->rangeFinal;
        }
        break;
        case OAC_RESET_STATE:
        {
            OAC_CLEAR((char*)&st->OAC_DECODER_RESET_START,
            sizeof(OacDecoder)
                - ((char*)&st->OAC_DECODER_RESET_START - (char*)st));

            celt_decoder_ctl(celt_dec, OAC_RESET_STATE);
            /* silk_dec_offset is zero whenever oac_decoder_init() skipped the
               SILK decoder, and silk_dec then aliases the OacDecoder header
               itself, so resetting it here would write SILK state over our own
               fields. Testing the offset keeps working whatever the skip
               condition in oac_decoder_init() grows into. The deep PLC below
               is not part of this: CELT uses it too, so it is always live. */
            if (st->silk_dec_offset != 0)
                oaci_silk_ResetDecoder( silk_dec );
#ifdef ENABLE_DEEP_PLC
            oaci_lpcnet_plc_reset( &st->lpcnet );
#endif
            st->stream_channels = st->channels;
            st->frame_size = st->Fs/400;
#ifdef ENABLE_OSCE_BWE
            /* DecControl is not part of the cleared area */
            st->DecControl.prev_osce_extended_mode = OSCE_MODE_CELT_ONLY;
#endif
        }
        break;
        case OAC_GET_SAMPLE_RATE_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->Fs;
        }
        break;
        case OAC_GET_FORMAT_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->format;
        }
        break;
        case OAC_GET_PITCH_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            if (st->prev_olac)
                *value = 0;
            else if (st->prev_mode == MODE_CELT_ONLY)
                ret = celt_decoder_ctl(celt_dec, OAC_GET_PITCH(value));
            else
                *value = st->DecControl.prevPitchLag;
        }
        break;
        case OAC_GET_GAIN_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->decode_gain;
        }
        break;
        case OAC_SET_GAIN_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value < -32768 || value > 32767) {
                goto bad_arg;
            }
            st->decode_gain = value;
        }
        break;
        case OAC_GET_LAST_PACKET_DURATION_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->last_packet_duration;
        }
        break;
        case OAC_SET_PHASE_INVERSION_DISABLED_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value < 0 || value > 1) {
                goto bad_arg;
            }
            ret = celt_decoder_ctl(celt_dec, OAC_SET_PHASE_INVERSION_DISABLED(value));
        }
        break;
        case OAC_GET_PHASE_INVERSION_DISABLED_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            ret = celt_decoder_ctl(celt_dec, OAC_GET_PHASE_INVERSION_DISABLED(value));
        }
        break;
        case OAC_SET_IGNORE_EXTENSIONS_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value < 0 || value > 1) {
                goto bad_arg;
            }
            st->ignore_extensions = value;
        }
        break;
        case OAC_GET_IGNORE_EXTENSIONS_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->ignore_extensions;
        }
        break;
#ifdef USE_WEIGHTS_FILE
        case OAC_SET_DNN_BLOB_REQUEST:
        {
            const unsigned char *data = va_arg(ap, const unsigned char *);
            oac_int32 len = va_arg(ap, oac_int32);
            if (len < 0 || data == NULL) {
                goto bad_arg;
            }
#ifdef ENABLE_DEEP_PLC
            ret = oaci_lpcnet_plc_load_model(&st->lpcnet, data, len);
#endif
            if (oaci_silk_LoadOSCEModels(silk_dec, data, len) != 0 || ret != 0)
                ret = OAC_BAD_ARG;
        }
        break;
#endif
        default:
            /*fprintf(stderr, "unknown oac_decoder_ctl() request: %d", request);*/
            ret = OAC_UNIMPLEMENTED;
            break;
    }

    va_end(ap);
    return ret;
bad_arg:
    va_end(ap);
    return OAC_BAD_ARG;
}

void oac_decoder_destroy(OacDecoder *st) {
    oac_free(st);
}


int oac_packet_get_bandwidth(const unsigned char *data, oac_int32 len) {
    int ret = oaci_packet_parse_toc(data, len, NULL, NULL, NULL, NULL);
    if (ret != OAC_OK)
        return ret;
    return oaci_toc_bandwidth(data[0]);
}

int oac_packet_get_nb_channels(const unsigned char packet[], oac_int32 len) {
    int channels;
    int ret = oaci_packet_parse_toc(packet, len, NULL, &channels, NULL, NULL);
    if (ret != OAC_OK)
        return ret;
    return channels;
}

int oac_packet_get_format(const unsigned char packet[], oac_int32 len) {
    int format;
    int ret = oaci_packet_parse_toc(packet, len, &format, NULL, NULL, NULL);
    if (ret != OAC_OK)
        return ret;
    return format;
}

int oac_packet_get_nb_frames(const unsigned char packet[], oac_int32 len) {
    int nb_frames;
    int ret = oaci_packet_parse_toc(packet, len, NULL, NULL, &nb_frames, NULL);
    if (ret != OAC_OK)
        return ret;
    return nb_frames;
}

int oac_packet_get_nb_samples(const unsigned char packet[], oac_int32 len,
                              oac_int32 Fs) {
    int samples;
    int count = oac_packet_get_nb_frames(packet, len);

    if (count < 0)
        return count;

    /* oac_packet_get_nb_frames() above already validated the ToC. */
    samples = count*oaci_toc_samples_per_frame(packet[0], Fs);
    /* Can't have more than 120 ms */
    if (samples*25 > Fs*3)
        return OAC_INVALID_PACKET;
    else
        return samples;
}

int oac_packet_has_lbrr(const unsigned char packet[], oac_int32 len) {
    int ret;
    const unsigned char *frames[OAC_MAX_FRAMES_PER_PACKET];
    oac_int32 size[OAC_MAX_FRAMES_PER_PACKET];
    int packet_mode, packet_frame_size, packet_stream_channels;
    int nb_frames = 1;
    int lbrr;

    /* Guard the ToC byte before anything reads it. */
    if (len < 1)
        return OAC_BAD_ARG;
    /* Validate the whole packet up front. Returning "no LBRR" for a packet
       oac_decode() would throw out would make this accessor the one public
       entry point that accepts a malformed packet, so the CELT early-out below
       has to come after the parse rather than before it. */
    ret = oac_packet_parse(packet, len, NULL, frames, size, NULL);
    if (ret <= 0)
        return ret;
    packet_mode = oaci_toc_mode(packet[0]);
    /* CELT and OLAC have no LBRR, and neither does an empty first frame. */
    if (packet_mode == MODE_CELT_ONLY || packet_mode == MODE_OLAC || size[0] == 0)
        return 0;
    packet_frame_size = oaci_toc_samples_per_frame(packet[0], 48000);
    if (packet_frame_size > 960)
        nb_frames = packet_frame_size/960;
    packet_stream_channels = oac_packet_get_nb_channels(packet, len);
    if (packet_stream_channels < 0)
        return packet_stream_channels;
    lbrr = (frames[0][0]>>(7 - nb_frames))&0x1;
    if (packet_stream_channels == 2)
        lbrr = lbrr || ((frames[0][0]>>(6 - 2*nb_frames))&0x1);
    return lbrr;
}

int oac_decoder_get_nb_samples(const OacDecoder *dec,
                               const unsigned char packet[], oac_int32 len) {
    return oac_packet_get_nb_samples(packet, len, dec->Fs);
}

struct OacDREDDecoder {
#ifdef ENABLE_DRED
    RDOVAEDec model;
#endif
    int loaded;
    int arch;
    oac_uint32 magic;
};

#if defined(ENABLE_DRED) && (defined(ENABLE_HARDENING) || defined(ENABLE_ASSERTIONS))
static void oaci_validate_dred_decoder(OacDREDDecoder *st) {
    celt_assert(st->magic == 0xD8EDDEC0);
# ifdef OAC_ARCHMASK
    celt_assert(st->arch >= 0);
    celt_assert(st->arch <= OAC_ARCHMASK);
# endif
}
# define VALIDATE_DRED_DECODER(st) oaci_validate_dred_decoder(st)
#else
# define VALIDATE_DRED_DECODER(st)
#endif


int oac_dred_decoder_get_size(void) {
    return sizeof(OacDREDDecoder);
}

#ifdef ENABLE_DRED
int oaci_dred_decoder_load_model(OacDREDDecoder *dec, const unsigned char *data, int len) {
    WeightArray *list;
    int ret;
    if (oaci_parse_weights(&list, data, len) < 0) return OAC_BAD_ARG;
    ret = oaci_init_rdovaedec(&dec->model, list);
    oac_free(list);
    if (ret == 0) dec->loaded = 1;
    return (ret == 0) ? OAC_OK : OAC_BAD_ARG;
}
#endif

int oac_dred_decoder_init(OacDREDDecoder *dec) {
    int ret = 0;
    dec->loaded = 0;
#if defined(ENABLE_DRED) && !defined(USE_WEIGHTS_FILE)
    ret = oaci_init_rdovaedec(&dec->model, oaci_rdovaedec_arrays);
    if (ret == 0) dec->loaded = 1;
#endif
    dec->arch = oac_select_arch();
    /* To make sure nobody forgets to init, use a magic number. */
    dec->magic = 0xD8EDDEC0;
    return (ret == 0) ? OAC_OK : OAC_UNIMPLEMENTED;
}

OacDREDDecoder *oac_dred_decoder_create(int *error) {
    int ret;
    OacDREDDecoder *dec;
    dec = (OacDREDDecoder *)oac_alloc(oac_dred_decoder_get_size());
    if (dec == NULL) {
        if (error)
            *error = OAC_ALLOC_FAIL;
        return NULL;
    }
    ret = oac_dred_decoder_init(dec);
    if (error)
        *error = ret;
    if (ret != OAC_OK) {
        oac_free(dec);
        dec = NULL;
    }
    return dec;
}

void oac_dred_decoder_destroy(OacDREDDecoder *dec) {
    if (dec) dec->magic = 0xDE57801D;
    oac_free(dec);
}

int oac_dred_decoder_ctl(OacDREDDecoder *dred_dec, int request, ...) {
#ifdef ENABLE_DRED
    int ret = OAC_OK;
    va_list ap;

    va_start(ap, request);
    (void)dred_dec;
    switch (request) {
# ifdef USE_WEIGHTS_FILE
        case OAC_SET_DNN_BLOB_REQUEST:
        {
            const unsigned char *data = va_arg(ap, const unsigned char *);
            oac_int32 len = va_arg(ap, oac_int32);
            if (len < 0 || data == NULL) {
                goto bad_arg;
            }
            ret = oaci_dred_decoder_load_model(dred_dec, data, len);
        }
        break;
# endif
        default:
            /*fprintf(stderr, "unknown oac_decoder_ctl() request: %d", request);*/
            ret = OAC_UNIMPLEMENTED;
            break;
    }
    va_end(ap);
    return ret;
# ifdef USE_WEIGHTS_FILE
bad_arg:
    va_end(ap);
    return OAC_BAD_ARG;
# endif
#else
    (void)dred_dec;
    (void)request;
    return OAC_UNIMPLEMENTED;
#endif
}

#ifdef ENABLE_DRED
static int oaci_dred_find_payload(const unsigned char *data, oac_int32 len, const unsigned char **payload,
                             int *dred_frame_offset) {
    OacExtensionIterator iter;
    oac_extension_data ext;
    const unsigned char *padding;
    oac_int32 padding_len;
    int nb_frames;
    const unsigned char *frames[OAC_MAX_FRAMES_PER_PACKET];
    oac_int32 size[OAC_MAX_FRAMES_PER_PACKET];
    int frame_size;
    int ret;

    *payload = NULL;
    /* Get the padding section of the packet. */
    ret = oac_packet_parse_impl(data, len, 0, NULL, frames, size, NULL, NULL,
    &padding, &padding_len);
    if (ret < 0)
        return ret;
    nb_frames = ret;
    /* The parse above already validated the ToC. */
    frame_size = oaci_toc_samples_per_frame(data[0], 48000);
    oac_extension_iterator_init(&iter, padding, padding_len, nb_frames);
    for (;;) {
        ret = oac_extension_iterator_find(&iter, &ext, DRED_EXTENSION_ID);
        if (ret <= 0)
            return ret;
        /* DRED position in the packet, in units of 2.5 ms like for the signaled DRED offset. */
        *dred_frame_offset = ext.frame*frame_size/120;
# ifdef DRED_EXPERIMENTAL_VERSION
        /* Check that temporary extension type and version match.
           This check will be removed once extension is finalized. */
        if (ext.len > DRED_EXPERIMENTAL_BYTES && ext.data[0] == 'D'
            && ext.data[1] == DRED_EXPERIMENTAL_VERSION) {
            *payload = ext.data + 2;
            return ext.len - 2;
        }
# else
        if (ext.len > 0) {
            *payload = ext.data;
            return ext.len;
        }
# endif
    }
}
#endif

int oac_dred_get_size(void) {
#ifdef ENABLE_DRED
    return sizeof(OacDRED);
#else
    return 0;
#endif
}

OacDRED *oac_dred_alloc(int *error) {
#ifdef ENABLE_DRED
    OacDRED *dec;
    dec = (OacDRED *)oac_alloc(oac_dred_get_size());
    if (dec == NULL) {
        if (error)
            *error = OAC_ALLOC_FAIL;
        return NULL;
    }
    OAC_CLEAR(dec, 1);
    return dec;
#else
    if (error)
        *error = OAC_UNIMPLEMENTED;
    return NULL;
#endif
}

void oac_dred_free(OacDRED *dec) {
#ifdef ENABLE_DRED
    oac_free(dec);
#else
    (void)dec;
#endif
}

int oac_dred_parse(OacDREDDecoder *dred_dec, OacDRED *dred, const unsigned char *data, oac_int32 len,
                   oac_int32 max_dred_samples, oac_int32 sampling_rate, int *dred_end, int defer_processing) {
#ifdef ENABLE_DRED
    const unsigned char *payload;
    oac_int32 payload_len;
    int dred_frame_offset = 0;
    VALIDATE_DRED_DECODER(dred_dec);
    if (!dred_dec->loaded) return OAC_UNIMPLEMENTED;
    dred->process_stage = -1;
    payload_len = oaci_dred_find_payload(data, len, &payload, &dred_frame_offset);
    if (payload_len < 0)
        return payload_len;
    if (payload != NULL) {
        int max_dred_features;
        max_dred_features = (100*max_dred_samples + sampling_rate - 1)/sampling_rate;
        oaci_dred_ec_decode(dred, payload, payload_len, max_dred_features, dred_frame_offset);
        if (!defer_processing)
            oac_dred_process(dred_dec, dred, dred);
        if (dred_end) *dred_end = IMAX(0, -dred->dred_offset*sampling_rate/400);
        return IMAX(0, dred->nb_latents*sampling_rate/25 - dred->dred_offset*sampling_rate/400);
    }
    if (dred_end) *dred_end = 0;
    return 0;
#else
    (void)dred_dec;
    (void)dred;
    (void)data;
    (void)len;
    (void)max_dred_samples;
    (void)sampling_rate;
    (void)defer_processing;
    (void)dred_end;
    return OAC_UNIMPLEMENTED;
#endif
}

int oac_dred_process(OacDREDDecoder *dred_dec, const OacDRED *src, OacDRED *dst) {
#ifdef ENABLE_DRED
    if (dred_dec == NULL || src == NULL || dst == NULL || (src->process_stage != 1 && src->process_stage != 2))
        return OAC_BAD_ARG;
    VALIDATE_DRED_DECODER(dred_dec);
    if (!dred_dec->loaded) return OAC_UNIMPLEMENTED;
    if (src != dst)
        OAC_COPY(dst, src, 1);
    if (dst->process_stage == 2)
        return OAC_OK;
    celt_assert(dst->nb_latents >= 0 && dst->nb_latents <= DRED_NUM_REDUNDANCY_FRAMES/2);
    oaci_DRED_rdovae_decode_all(&dred_dec->model, dst->fec_features, dst->state, dst->latents, dst->nb_latents,
    dred_dec->arch);
    dst->process_stage = 2;
    return OAC_OK;
#else
    (void)dred_dec;
    (void)src;
    (void)dst;
    return OAC_UNIMPLEMENTED;
#endif
}

int oac_decoder_dred_decode(OacDecoder *st, const OacDRED *dred, oac_int32 dred_offset, oac_int16 *pcm,
                            oac_int32 frame_size) {
#ifdef ENABLE_DRED
    VARDECL(float, out);
    int ret, i;
    ALLOC_STACK;
    if (frame_size <= 0) {
        RESTORE_STACK;
        return OAC_BAD_ARG;
    }

    celt_assert(st->channels >= 1 && st->channels <= OAC_MAX_CHANNELS);
    ALLOC(out, frame_size*st->channels, float);

    ret = oac_decode_native(st, NULL, 0, out, frame_size, 0, 0, NULL, 1, dred, dred_offset);
    if (ret > 0) {
        for (i = 0; i < ret*st->channels; i++)
            pcm[i] = RES2INT16(out[i]);
    }
    RESTORE_STACK;
    return ret;
#else
    (void)st;
    (void)dred;
    (void)dred_offset;
    (void)pcm;
    (void)frame_size;
    return OAC_UNIMPLEMENTED;
#endif
}

int oac_decoder_dred_decode24(OacDecoder *st, const OacDRED *dred, oac_int32 dred_offset, oac_int32 *pcm,
                              oac_int32 frame_size) {
#ifdef ENABLE_DRED
    VARDECL(float, out);
    int ret, i;
    ALLOC_STACK;

    if (frame_size <= 0) {
        RESTORE_STACK;
        return OAC_BAD_ARG;
    }

    celt_assert(st->channels >= 1 && st->channels <= OAC_MAX_CHANNELS);
    ALLOC(out, frame_size*st->channels, float);

    ret = oac_decode_native(st, NULL, 0, out, frame_size, 0, 0, NULL, 1, dred, dred_offset);
    if (ret > 0) {
        for (i = 0; i < ret*st->channels; i++)
            pcm[i] = RES2INT24(out[i]);
    }
    RESTORE_STACK;
    return ret;
#else
    (void)st;
    (void)dred;
    (void)dred_offset;
    (void)pcm;
    (void)frame_size;
    return OAC_UNIMPLEMENTED;
#endif
}

int oac_decoder_dred_decode_float(OacDecoder *st, const OacDRED *dred, oac_int32 dred_offset, float *pcm,
                                  oac_int32 frame_size) {
#ifdef ENABLE_DRED
    if (frame_size <= 0)
        return OAC_BAD_ARG;
    return oac_decode_native(st, NULL, 0, pcm, frame_size, 0, 0, NULL, 0, dred, dred_offset);
#else
    (void)st;
    (void)dred;
    (void)dred_offset;
    (void)pcm;
    (void)frame_size;
    return OAC_UNIMPLEMENTED;
#endif
}
