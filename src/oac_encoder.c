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

/* Copyright (c) 2010-2011 Xiph.Org Foundation, Skype Limited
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

#include <stdarg.h>
#include "celt.h"
#include "entenc.h"
#include "modes.h"
#include "API.h"
#include "stack_alloc.h"
#include "float_cast.h"
#include "oac.h"
#include "arch.h"
#include "pitch.h"
#include "oac_private.h"
#include "olac.h"
#include "os_support.h"
#include "cpu_support.h"
#include "analysis.h"
#include "mathops.h"
#include "tuning_parameters.h"

#ifdef ENABLE_DRED
# include "dred_coding.h"
#endif

#ifdef FIXED_POINT
# include "fixed/structs_FIX.h"
#else
# include "float/structs_FLP.h"
#endif
#ifdef ENABLE_OSCE_TRAINING_DATA
# include <stdio.h>
#endif

#ifdef ENABLE_QEXT
# define MAX_ENCODER_BUFFER 960
#else
# define MAX_ENCODER_BUFFER 480
#endif

#define PSEUDO_SNR_THRESHOLD 316.23f    /* 10^(25/10) */

typedef struct {
    oac_val32 XX, XY, YY;
    oac_val16 smoothed_width;
    oac_val16 max_follower;
} StereoWidthState;

struct OacEncoder {
    int celt_enc_offset;
    int silk_enc_offset;
    int olac_enc_offset;
    silk_EncControlStruct silk_mode;
#ifdef ENABLE_DRED
    DREDEnc dred_encoder;
#endif
    int application;
    int channels;
    int format;                               /* OAC_FORMAT_STANDARD or OAC_FORMAT_AMBISONICS */
    int delay_compensation;
    int force_channels;
    int signal_type;
    int user_bandwidth;
    int max_bandwidth;
    int user_forced_mode;
    int voice_ratio;
    oac_int32 Fs;
    int use_vbr;
    int vbr_constraint;
    int variable_duration;
    oac_int32 bitrate_bps;
    oac_int32 user_bitrate_bps;
    int lsb_depth;
    int encoder_buffer;
    int lfe;
    int arch;
    int use_dtx;                          /* general DTX for both SILK and CELT */
    int fec_config;
    int lossy_fallback;
#ifndef DISABLE_FLOAT_API
    TonalityAnalysisState analysis;
#endif

#define OAC_ENCODER_RESET_START stream_channels
    int stream_channels;
    oac_int16 hybrid_stereo_width_Q14;
    oac_int32 variable_HP_smth2_Q15;
    oac_val16 prev_HB_gain;
    oac_val32 hp_mem[2*OAC_MAX_CHANNELS];
    int mode;
    int prev_mode;
    /* prev_mode is MODE_CELT_ONLY after an OLAC frame; this says the CELT
       memories are stale and must be refreshed from OLAC's before CELT runs. */
    int prev_olac;
    /* The last 2.5 ms that OLAC or CELT coded, and one more sample to prime
       the pre-emphasis: the history that CELT's analysis looks back on when
       it takes over from OLAC. */
    oac_res olac_lookback[MAX_CHANNELS*(2*HALF_OVERLAP + 1)];
    int prev_channels;
    int prev_framesize;
    int bandwidth;
    /* Bandwidth determined automatically from the rate (before any other adjustment) */
    int auto_bandwidth;
    int silk_bw_switch;
    /* Sampling rate (at the API level) */
    int first;
    celt_glog * energy_masking;
    StereoWidthState width_mem;
#ifndef DISABLE_FLOAT_API
    int detected_bandwidth;
#endif
    int nb_no_activity_ms_Q1;
    oac_val32 peak_signal_energy;
#ifdef ENABLE_DRED
    int dred_duration;
    int dred_q0;
    int dred_dQ;
    int dred_qmax;
    int dred_target_chunks;
    unsigned char activity_mem[DRED_MAX_FRAMES*4]; /* 2.5ms resolution*/
#endif
    int nonfinal_frame;          /* current frame is not the final in a packet */
    oac_uint32 rangeFinal;
    /* Needs to be the last field because it may be partially or completely omitted. */
    oac_res delay_buffer[MAX_ENCODER_BUFFER*2];
};

/* Transition tables for the voice and music. First column is the
   middle (memoriless) threshold. The second column is the hysteresis
   (difference with the middle) */
static const oac_int32 mono_voice_bandwidth_thresholds[8] = {
    9000,  700,      /* NB<->MB */
    9000,  700,      /* MB<->WB */
    13500, 1000,     /* WB<->SWB */
    14000, 2000,     /* SWB<->FB */
};
static const oac_int32 mono_music_bandwidth_thresholds[8] = {
    9000,  700,      /* NB<->MB */
    9000,  700,      /* MB<->WB */
    11000, 1000,     /* WB<->SWB */
    12000, 2000,     /* SWB<->FB */
};
static const oac_int32 stereo_voice_bandwidth_thresholds[8] = {
    9000,  700,      /* NB<->MB */
    9000,  700,      /* MB<->WB */
    13500, 1000,     /* WB<->SWB */
    14000, 2000,     /* SWB<->FB */
};
static const oac_int32 stereo_music_bandwidth_thresholds[8] = {
    9000,  700,      /* NB<->MB */
    9000,  700,      /* MB<->WB */
    11000, 1000,     /* WB<->SWB */
    12000, 2000,     /* SWB<->FB */
};
/* Threshold bit-rates for switching between mono and stereo */
static const oac_int32 stereo_voice_threshold = 19000;
static const oac_int32 stereo_music_threshold = 17000;

/* Threshold bit-rate for switching between SILK/hybrid and CELT-only */
static const oac_int32 mode_thresholds[2][2] = {
    /* voice */ /* music */
    {  64000,      10000},   /* mono */
    {  44000,      10000},   /* stereo */
};

static const oac_int32 fec_thresholds[] = {
    12000, 1000,     /* NB */
    14000, 1000,     /* MB */
    16000, 1000,     /* WB */
    20000, 1000,     /* SWB */
    22000, 1000,     /* FB */
};

int oac_encoder_get_size(int channels, int format) {
    int ret;
    ret = oac_encoder_init(NULL, 48000, channels, format, OAC_APPLICATION_AUDIO);
    if (ret < 0)
        return 0;
    else
        return ret;
}

/* OLAC only runs at 48 kHz, on mono and stereo (see oaci_validate_config()). */
static int oaci_lossless_supported(oac_int32 Fs, int channels, int format) {
    return Fs == 48000 && format == OAC_FORMAT_STANDARD && channels <= MAX_CHANNELS;
}

int oac_encoder_init(OacEncoder* st, oac_int32 Fs, int channels, int format, int application) {
    void *silk_enc = NULL;
    CELTEncoder *celt_enc = NULL;
    int err;
    int ret, silkEncSizeBytes, celtEncSizeBytes = 0, olacEncSizeBytes = 0;
    int tot_size;
    int base_size;
    int skip_silk = 0;

    /* Validate sample rate */
    if (Fs != 48000 && Fs != 24000 && Fs != 16000 && Fs != 12000 && Fs != 8000
#ifdef ENABLE_QEXT
         && Fs != 96000
#endif
         )
        return OAC_BAD_ARG;

    /* Validate format and channel count */
    if (!oaci_validate_format_channels(format, channels))
        return OAC_BAD_ARG;
    /* The bitstream codes ambisonics up to OAC_MAX_AMBISONICS_ORDER, but we
       only have projection matrices up to OAC_MAX_ENCODER_AMBISONICS_ORDER, so
       the encoder rejects the higher orders even though they are decodable. */
    if (format == OAC_FORMAT_AMBISONICS
        && channels > (OAC_MAX_ENCODER_AMBISONICS_ORDER+1)*(OAC_MAX_ENCODER_AMBISONICS_ORDER+1))
        return OAC_BAD_ARG;
    /* Validate application */
    if (application != OAC_APPLICATION_VOIP && application != OAC_APPLICATION_AUDIO
        && application != OAC_APPLICATION_RESTRICTED_LOWDELAY
        && application != OAC_APPLICATION_RESTRICTED_SILK
        && application != OAC_APPLICATION_RESTRICTED_CELT
        && application != OAC_APPLICATION_LOSSLESS)
        return OAC_BAD_ARG;
    if (application == OAC_APPLICATION_LOSSLESS && !oaci_lossless_supported(Fs, channels, format))
        return OAC_BAD_ARG;
    /* SILK only ever codes one or two channels, and ambisonics is always coded
       with CELT (see the MODE_CELT_ONLY override in oac_encode_native()) at
       every order including order 0, so neither allocates a SILK encoder.
       OAC_APPLICATION_RESTRICTED_SILK allocates no CELT encoder at all, so it
       can never be combined with either; that has to be rejected for every
       ambisonics order, not just the multi-channel ones, since order 0 is a
       single channel and would otherwise slip through and then dereference a
       NULL CELT encoder. */
    if (format == OAC_FORMAT_AMBISONICS || channels > 2) {
        if (application == OAC_APPLICATION_RESTRICTED_SILK)
            return OAC_BAD_ARG;
        skip_silk = 1;
    }
    /* Create SILK encoder */
    if (skip_silk) {
        silkEncSizeBytes = 0;
    } else {
        ret = oaci_silk_Get_Encoder_Size( &silkEncSizeBytes, IMIN(channels, 2) );
        if (ret)
            return OAC_BAD_ARG;
        silkEncSizeBytes = oaci_align(silkEncSizeBytes);
        if (application == OAC_APPLICATION_RESTRICTED_CELT)
            silkEncSizeBytes = 0;
    }
    if (application != OAC_APPLICATION_RESTRICTED_SILK)
        celtEncSizeBytes = oaci_align(oaci_celt_encoder_get_size(channels));
    olacEncSizeBytes = oaci_align(sizeof(OlacEncoder));
    base_size = oaci_align(sizeof(OacEncoder));
    /* delay_buffer is declared as [MAX_ENCODER_BUFFER*2] in OacEncoder, sized for stereo.
       Subtract unused portions: full buffer for restricted modes or >2 channels,
       half buffer for mono. Multi-channel ambisonics doesn't use the delay buffer. */
    if (application == OAC_APPLICATION_RESTRICTED_SILK || application == OAC_APPLICATION_RESTRICTED_CELT || channels > 2) {
        base_size = oaci_align(base_size - MAX_ENCODER_BUFFER*2*sizeof(oac_res));
    } else if (channels == 1)
        base_size = oaci_align(base_size - MAX_ENCODER_BUFFER*sizeof(oac_res));
    tot_size = base_size + silkEncSizeBytes + celtEncSizeBytes + olacEncSizeBytes;
    if (st == NULL) {
        return tot_size;
    }
    OAC_CLEAR((char*)st, tot_size);
    st->silk_enc_offset = base_size;
    st->celt_enc_offset = st->silk_enc_offset + silkEncSizeBytes;
    st->olac_enc_offset = st->celt_enc_offset + celtEncSizeBytes;

    st->stream_channels = st->channels = channels;
    st->format = format;

    st->Fs = Fs;

    st->arch = oac_select_arch();

    /* Initialize SILK encoder (skip for multi-channel ambisonics) */
    ret = 0;
    if (application != OAC_APPLICATION_RESTRICTED_CELT && !skip_silk) {
        silk_enc = (char*)st + st->silk_enc_offset;
        ret = oaci_silk_InitEncoder( silk_enc, IMIN(st->channels, 2), st->arch, &st->silk_mode );
    }
    if (ret) return OAC_INTERNAL_ERROR;

    /* default SILK parameters (only used for 1-2 channel modes) */
    st->silk_mode.nChannelsAPI              = IMIN(channels, 2);
    st->silk_mode.nChannelsInternal         = IMIN(channels, 2);
    st->silk_mode.API_sampleRate            = st->Fs;
    st->silk_mode.maxInternalSampleRate     = 16000;
    st->silk_mode.minInternalSampleRate     = 8000;
    st->silk_mode.desiredInternalSampleRate = 16000;
    st->silk_mode.payloadSize_ms            = 20;
    st->silk_mode.bitRate                   = 25000;
    st->silk_mode.packetLossPercentage      = 0;
    st->silk_mode.complexity                = 9;
    st->silk_mode.useInBandFEC              = 0;
    st->silk_mode.useDRED                   = 0;
    st->silk_mode.useDTX                    = 0;
    st->silk_mode.useCBR                    = 0;
    st->silk_mode.reducedDependency         = 0;

    /* Create CELT encoder */
    /* Initialize CELT encoder */
    if (application != OAC_APPLICATION_RESTRICTED_SILK) {
        celt_enc = (CELTEncoder*)((char*)st + st->celt_enc_offset);
        err = oaci_celt_encoder_init(celt_enc, Fs, channels, st->arch, st->format);
        if (err != OAC_OK) return OAC_INTERNAL_ERROR;
        celt_encoder_ctl(celt_enc, CELT_SET_SIGNALLING(0));
        celt_encoder_ctl(celt_enc, OAC_SET_COMPLEXITY(st->silk_mode.complexity));
    }

#ifdef ENABLE_DRED
    /* Initialize DRED Encoder */
    oaci_dred_encoder_init( &st->dred_encoder, Fs, channels );
#endif

    st->use_vbr = 1;
    /* Makes constrained VBR the default (safer for real-time use) */
    st->vbr_constraint = 1;
    st->user_bitrate_bps = OAC_AUTO;
    st->bitrate_bps = 3000 + Fs*channels;
    st->application = application;
    st->signal_type = OAC_AUTO;
    st->user_bandwidth = OAC_AUTO;
    st->max_bandwidth = OAC_BANDWIDTH_FULLBAND;
    st->force_channels = OAC_AUTO;
    st->user_forced_mode = OAC_AUTO;
    st->voice_ratio = -1;
    /* delay_buffer is sized for MAX_ENCODER_BUFFER*2 samples (stereo only).
       For multi-channel ambisonics or restricted modes, we disable it. */
    if (application != OAC_APPLICATION_RESTRICTED_CELT && application != OAC_APPLICATION_RESTRICTED_SILK && channels <= 2)
        st->encoder_buffer = st->Fs/100;
    else
        st->encoder_buffer = 0;
    st->lsb_depth = 24;
    st->variable_duration = OAC_FRAMESIZE_ARG;

    /* Delay compensation of 4 ms (2.5 ms for SILK's extra look-ahead
     + 1.5 ms for SILK resamplers and stereo prediction). It prepends history
     read out of delay_buffer, so it needs encoder_buffer to be non-zero;
     ambisonics has always been coded without it, including at order 0 where
     the buffer does exist. Deciding it here keeps oac_encode_native() and
     OAC_GET_LOOKAHEAD from having to restate the condition. */
    if (st->encoder_buffer != 0 && format != OAC_FORMAT_AMBISONICS)
        st->delay_compensation = st->Fs/250;
    else
        st->delay_compensation = 0;

    st->hybrid_stereo_width_Q14 = 1<<14;
    st->prev_HB_gain = Q15ONE;
    st->variable_HP_smth2_Q15 = silk_LSHIFT( oaci_silk_lin2log( VARIABLE_HP_MIN_CUTOFF_HZ ), 8 );
    st->first = 1;
    st->mode = MODE_HYBRID;
    st->bandwidth = OAC_BANDWIDTH_FULLBAND;

#ifndef DISABLE_FLOAT_API
    oaci_tonality_analysis_init(&st->analysis, st->Fs);
    st->analysis.application = st->application;
#endif

    return OAC_OK;
}

/* Bits 0-4 of the main ToC byte: mode, bandwidth and frame duration. The S bit
   and everything in the extended ToC byte are filled in by oaci_write_toc(). */
static unsigned char oaci_gen_toc(int mode, int framerate, int bandwidth) {
    int period;
    unsigned char toc;
    period = 0;
    while (framerate < 400) {
        framerate <<= 1;
        period++;
    }
    if (mode == MODE_OLAC) {
        toc = 0x80;
        toc |= period<<3;
    } else if (mode == MODE_SILK_ONLY) {
        toc = (bandwidth - OAC_BANDWIDTH_NARROWBAND)<<5;
        toc |= (period - 2)<<3;
    } else if (mode == MODE_CELT_ONLY) {
        int tmp = bandwidth - OAC_BANDWIDTH_MEDIUMBAND;
        if (tmp < 1)
            tmp = 1;
        toc = 0x80;
        toc |= tmp<<5;
        toc |= period<<3;
    } else { /* Hybrid */
        toc = 0x60;
        toc |= (bandwidth - OAC_BANDWIDTH_SUPERWIDEBAND)<<4;
        toc |= (period - 2)<<3;
    }
    return toc;
}

#ifdef FIXED_POINT
/* Second order ARMA filter, alternative implementation */
void oaci_silk_biquad_res(
    const oac_res              *in,                /* I     input signal                                               */
    const oac_int32            *B_Q28,             /* I     MA coefficients [3]                                        */
    const oac_int32            *A_Q28,             /* I     AR coefficients [2]                                        */
    oac_int32                  *S,                 /* I/O   State vector [2]                                           */
    oac_res                    *out,               /* O     output signal                                              */
    const oac_int32 len,                           /* I     signal length (must be even)                               */
    int stride) {
    /* DIRECT FORM II TRANSPOSED (uses 2 element state vector) */
    oac_int k;
    oac_int32 inval, A0_U_Q28, A0_L_Q28, A1_U_Q28, A1_L_Q28, out32_Q14;

    /* Negate A_Q28 values and split in two parts */
    A0_L_Q28 = (-A_Q28[ 0 ])&0x00003FFF;            /* lower part */
    A0_U_Q28 = silk_RSHIFT( -A_Q28[ 0 ], 14 );      /* upper part */
    A1_L_Q28 = (-A_Q28[ 1 ])&0x00003FFF;            /* lower part */
    A1_U_Q28 = silk_RSHIFT( -A_Q28[ 1 ], 14 );      /* upper part */

    for (k = 0; k < len; k++) {
        /* S[ 0 ], S[ 1 ]: Q12 */
        inval = RES2INT16(in[ k*stride ]);
        out32_Q14 = silk_LSHIFT( silk_SMLAWB( S[ 0 ], B_Q28[ 0 ], inval ), 2 );

        S[ 0 ] = S[1] + silk_RSHIFT_ROUND( silk_SMULWB( out32_Q14, A0_L_Q28 ), 14 );
        S[ 0 ] = silk_SMLAWB( S[ 0 ], out32_Q14, A0_U_Q28 );
        S[ 0 ] = silk_SMLAWB( S[ 0 ], B_Q28[ 1 ], inval);

        S[ 1 ] = silk_RSHIFT_ROUND( silk_SMULWB( out32_Q14, A1_L_Q28 ), 14 );
        S[ 1 ] = silk_SMLAWB( S[ 1 ], out32_Q14, A1_U_Q28 );
        S[ 1 ] = silk_SMLAWB( S[ 1 ], B_Q28[ 2 ], inval );

        /* Scale back to Q0 and saturate */
        out[ k*stride ] = INT16TORES( silk_SAT16( silk_RSHIFT( out32_Q14 + (1<<14) - 1, 14 )));
    }
}
#else
static void oaci_silk_biquad_res(
    const oac_res        *in,            /* I:    Input signal                   */
    const oac_int32      *B_Q28,         /* I:    MA coefficients [3]            */
    const oac_int32      *A_Q28,         /* I:    AR coefficients [2]            */
    oac_val32            *S,             /* I/O:  State vector [2]               */
    oac_res              *out,           /* O:    Output signal                  */
    const oac_int32 len,                 /* I:    Signal length (must be even)   */
    int stride) {
    /* DIRECT FORM II TRANSPOSED (uses 2 element state vector) */
    oac_int k;
    oac_val32 vout;
    oac_val32 inval;
    oac_val32 A[2], B[3];

    A[0] = (oac_val32)(A_Q28[0]*(1.f/((oac_int32)1<<28)));
    A[1] = (oac_val32)(A_Q28[1]*(1.f/((oac_int32)1<<28)));
    B[0] = (oac_val32)(B_Q28[0]*(1.f/((oac_int32)1<<28)));
    B[1] = (oac_val32)(B_Q28[1]*(1.f/((oac_int32)1<<28)));
    B[2] = (oac_val32)(B_Q28[2]*(1.f/((oac_int32)1<<28)));

    /* Negate A_Q28 values and split in two parts */

    for (k = 0; k < len; k++) {
        /* S[ 0 ], S[ 1 ]: Q12 */
        inval = in[ k*stride ];
        vout = S[ 0 ] + B[0]*inval;

        S[ 0 ] = S[1] - vout*A[0] + B[1]*inval;

        S[ 1 ] = -vout*A[1] + B[2]*inval + VERY_SMALL;

        /* Scale back to Q0 and saturate */
        out[ k*stride ] = vout;
    }
}
#endif

static void oaci_hp_cutoff(const oac_res *in, oac_int32 cutoff_Hz, oac_res *out, oac_val32 *hp_mem, int len, int channels,
                      oac_int32 Fs, int arch) {
    oac_int32 B_Q28[ 3 ], A_Q28[ 2 ];
    oac_int32 Fc_Q19, r_Q28, r_Q22;
    (void)arch;

    silk_assert( cutoff_Hz <= silk_int32_MAX/SILK_FIX_CONST( 1.5*3.14159/1000, 19 ));
    Fc_Q19 = silk_DIV32_16( silk_SMULBB( SILK_FIX_CONST( 1.5*3.14159/1000, 19 ), cutoff_Hz ), Fs/1000 );
    silk_assert( Fc_Q19 > 0 && Fc_Q19 < 32768 );

    r_Q28 = SILK_FIX_CONST( 1.0, 28 ) - silk_MUL( SILK_FIX_CONST( 0.92, 9 ), Fc_Q19 );

    /* b = r * [ 1; -2; 1 ]; */
    /* a = [ 1; -2 * r * ( 1 - 0.5 * Fc^2 ); r^2 ]; */
    B_Q28[ 0 ] = r_Q28;
    B_Q28[ 1 ] = silk_LSHIFT( -r_Q28, 1 );
    B_Q28[ 2 ] = r_Q28;

    /* -r * ( 2 - Fc * Fc ); */
    r_Q22  = silk_RSHIFT( r_Q28, 6 );
    A_Q28[ 0 ] = silk_SMULWW( r_Q22, silk_SMULWW( Fc_Q19, Fc_Q19 ) - SILK_FIX_CONST( 2.0,  22 ));
    A_Q28[ 1 ] = silk_SMULWW( r_Q22, r_Q22 );

    oaci_silk_biquad_res( in, B_Q28, A_Q28, hp_mem, out, len, channels );
    if (channels == 2) {
        oaci_silk_biquad_res( in + 1, B_Q28, A_Q28, hp_mem + 2, out + 1, len, channels );
    }
}

#ifdef FIXED_POINT
static void oaci_dc_reject(const oac_res *in, oac_int32 cutoff_Hz, oac_res *out, oac_val32 *hp_mem, int len, int channels,
                      oac_int32 Fs) {
    int c, i;
    int shift;

    /* Approximates -round(log2(6.3*cutoff_Hz/Fs)) */
    shift = oaci_celt_ilog2(Fs/(cutoff_Hz*4));
    for (c = 0; c < channels; c++) {
        for (i = 0; i < len; i++) {
            oac_val32 x, y;
            /* Saturate at +6 dBFS to avoid any wrap-around. */
            x = SATURATE((oac_val32)in[channels*i + c], (1<<16<<RES_SHIFT) - 1);
            x = SHL32(x, 14 - RES_SHIFT);
            y = x - hp_mem[2*c];
            hp_mem[2*c] = hp_mem[2*c] + PSHR32(x - hp_mem[2*c], shift);
            /* Don't saturate if we have the headroom to avoid it. */
            out[channels*i + c] = PSHR32(y, 14 - RES_SHIFT);
        }
    }
}

#else
static void oaci_dc_reject(const oac_val16 *in, oac_int32 cutoff_Hz, oac_val16 *out, oac_val32 *hp_mem, int len,
                      int channels, oac_int32 Fs) {
    int c, i;
    float coef, coef2;
    coef = 6.3f*cutoff_Hz/Fs;
    coef2 = 1 - coef;
    if (channels == 2) {
        float m0, m2;
        m0 = hp_mem[0];
        m2 = hp_mem[2];
        for (i = 0; i < len; i++) {
            oac_val32 x0, x1, out0, out1;
            x0 = in[2*i + 0];
            x1 = in[2*i + 1];
            out0 = x0 - m0;
            out1 = x1 - m2;
            m0 = coef*x0 + VERY_SMALL + coef2*m0;
            m2 = coef*x1 + VERY_SMALL + coef2*m2;
            out[2*i + 0] = out0;
            out[2*i + 1] = out1;
        }
        hp_mem[0] = m0;
        hp_mem[2] = m2;
    } else {
        for (c = 0; c < channels; c++) {
            float m;
            m = hp_mem[2*c];
            for (i = 0; i < len; i++) {
                oac_val32 x, y;
                x = in[channels*i + c];
                y = x - m;
                m = coef*x + VERY_SMALL + coef2*m;
                out[channels*i + c] = y;
            }
            hp_mem[2*c] = m;
        }
    }
}
#endif

static void oaci_stereo_fade(const oac_res *in, oac_res *out, oac_val16 g1, oac_val16 g2,
                        int overlap48, int frame_size, int channels, const celt_coef *window, oac_int32 Fs) {
    int i;
    int overlap;
    int inc;
    inc = IMAX(1, 48000/Fs);
    overlap = overlap48/inc;
    g1 = Q15ONE - g1;
    g2 = Q15ONE - g2;
    for (i = 0; i < overlap; i++) {
        oac_val32 diff;
        oac_val16 g, w;
        w = COEF2VAL16(window[i*inc]);
        w = MULT16_16_Q15(w, w);
        g = SHR32(MAC16_16(MULT16_16(w, g2),
             Q15ONE - w, g1), 15);
        diff = HALF32((oac_val32)in[i*channels] - (oac_val32)in[i*channels + 1]);
        diff = MULT16_RES_Q15(g, diff);
        out[i*channels] = out[i*channels] - diff;
        out[i*channels + 1] = out[i*channels + 1] + diff;
    }
    for (; i < frame_size; i++) {
        oac_val32 diff;
        diff = HALF32((oac_val32)in[i*channels] - (oac_val32)in[i*channels + 1]);
        diff = MULT16_RES_Q15(g2, diff);
        out[i*channels] = out[i*channels] - diff;
        out[i*channels + 1] = out[i*channels + 1] + diff;
    }
}

static void oaci_gain_fade(const oac_res *in, oac_res *out, oac_val16 g1, oac_val16 g2,
                      int overlap48, int frame_size, int channels, const celt_coef *window, oac_int32 Fs) {
    int i;
    int inc;
    int overlap;
    int c;
    inc = IMAX(1, 48000/Fs);
    overlap = overlap48/inc;
    if (channels == 1) {
        for (i = 0; i < overlap; i++) {
            oac_val16 g, w;
            w = COEF2VAL16(window[i*inc]);
            w = MULT16_16_Q15(w, w);
            g = SHR32(MAC16_16(MULT16_16(w, g2),
                Q15ONE - w, g1), 15);
            out[i] = MULT16_RES_Q15(g, in[i]);
        }
    } else {
        for (i = 0; i < overlap; i++) {
            oac_val16 g, w;
            w = COEF2VAL16(window[i*inc]);
            w = MULT16_16_Q15(w, w);
            g = SHR32(MAC16_16(MULT16_16(w, g2),
                Q15ONE - w, g1), 15);
            out[i*2] = MULT16_RES_Q15(g, in[i*2]);
            out[i*2 + 1] = MULT16_RES_Q15(g, in[i*2 + 1]);
        }
    }
    c = 0; do {
        for (i = overlap; i < frame_size; i++) {
            out[i*channels + c] = MULT16_RES_Q15(g2, in[i*channels + c]);
        }
    } while (++c < channels);
}

OacEncoder *oac_encoder_create(oac_int32 Fs, int channels, int format, int application, int *error) {
    int ret;
    OacEncoder *st;
    int size;
    if ((Fs != 48000 && Fs != 24000 && Fs != 16000 && Fs != 12000 && Fs != 8000
#ifdef ENABLE_QEXT
         && Fs != 96000
#endif
         ) || !oaci_validate_format_channels(format, channels)
        /* Only the orders we have projection matrices for; see
           oac_encoder_init(). */
        || (format == OAC_FORMAT_AMBISONICS
            && channels > (OAC_MAX_ENCODER_AMBISONICS_ORDER+1)*(OAC_MAX_ENCODER_AMBISONICS_ORDER+1))
        || (application != OAC_APPLICATION_VOIP && application != OAC_APPLICATION_AUDIO
            && application != OAC_APPLICATION_RESTRICTED_LOWDELAY
            && application != OAC_APPLICATION_RESTRICTED_SILK
            && application != OAC_APPLICATION_RESTRICTED_CELT
            && application != OAC_APPLICATION_LOSSLESS)
        || (application == OAC_APPLICATION_LOSSLESS && !oaci_lossless_supported(Fs, channels, format))
        /* Repeated from oac_encoder_init() so the caller gets OAC_BAD_ARG from
           the argument check rather than from the size probe below. The probe
           now propagates its own error too, so this is belt and braces. */
        || (format == OAC_FORMAT_AMBISONICS
            && application == OAC_APPLICATION_RESTRICTED_SILK)) {
        if (error)
            *error = OAC_BAD_ARG;
        return NULL;
    }
    size = oac_encoder_init(NULL, Fs, channels, format, application);
    if (size <= 0) {
        if (error)
            *error = size < 0 ? size : OAC_INTERNAL_ERROR;
        return NULL;
    }
    st = (OacEncoder *)oac_alloc(size);
    if (st == NULL) {
        if (error)
            *error = OAC_ALLOC_FAIL;
        return NULL;
    }
    ret = oac_encoder_init(st, Fs, channels, format, application);
    if (error)
        *error = ret;
    if (ret != OAC_OK) {
        oac_free(st);
        st = NULL;
    }
    return st;
}

#ifdef ENABLE_DRED

static const float dred_bits_table[16] = {73.2f, 68.1f, 62.5f, 57.0f, 51.5f, 45.7f, 39.9f, 32.4f, 26.4f, 20.4f, 16.3f,
                                          13.f, 9.3f, 8.2f, 7.2f, 6.4f};
static int oaci_estimate_dred_bitrate(int q0, int dQ, int qmax, int duration, oac_int32 target_bits, int *target_chunks) {
    int dred_chunks;
    int i;
    float bits;
    /* Signaling DRED costs 3 bytes. */
    bits = 8*(3 + DRED_EXPERIMENTAL_BYTES);
    /* Approximation for the size of the IS. */
    bits += 50.f + dred_bits_table[q0];
    dred_chunks = IMIN((duration + 5)/4, DRED_NUM_REDUNDANCY_FRAMES/2);
    if (target_chunks != NULL) *target_chunks = 0;
    for (i = 0; i < dred_chunks; i++) {
        int q = oaci_compute_quantizer(q0, dQ, qmax, i);
        bits += dred_bits_table[q];
        if (target_chunks != NULL && bits < target_bits) *target_chunks = i + 1;
    }
    return (int)floor(.5f + bits);
}

static oac_int32 oaci_compute_dred_bitrate(OacEncoder *st, oac_int32 bitrate_bps, int frame_size) {
    float dred_frac;
    int bitrate_offset;
    oac_int32 dred_bitrate;
    oac_int32 target_dred_bitrate;
    int target_chunks;
    oac_int32 max_dred_bits;
    int q0, dQ, qmax;
    if (st->silk_mode.useInBandFEC) {
        dred_frac = MIN16(.7f, 3.f*st->silk_mode.packetLossPercentage/100.f);
        bitrate_offset = 20000;
    } else {
        if (st->silk_mode.packetLossPercentage > 5) {
            dred_frac = MIN16(.8f, .55f + st->silk_mode.packetLossPercentage/100.f);
        } else {
            dred_frac = 12*st->silk_mode.packetLossPercentage/100.f;
        }
        bitrate_offset = 12000;
    }
    /* Account for the fact that longer packets require less redundancy. */
    dred_frac = dred_frac/(dred_frac + (1 - dred_frac)*(frame_size*50.f)/st->Fs);
    /* Approximate fit based on a few experiments. Could probably be improved. */
    q0 = IMIN(15, IMAX(4, 51 - 3*EC_ILOG(IMAX(1, bitrate_bps - bitrate_offset))));
    dQ = bitrate_bps - bitrate_offset > 36000 ? 3 : 5;
    qmax = 15;
    target_dred_bitrate = IMAX(0, (int)(dred_frac*(bitrate_bps - bitrate_offset)));
    if (st->dred_duration > 0) {
        oac_int32 target_bits = oaci_bitrate_to_bits(target_dred_bitrate, st->Fs, frame_size);
        max_dred_bits = oaci_estimate_dred_bitrate(q0, dQ, qmax, st->dred_duration, target_bits, &target_chunks);
    } else {
        max_dred_bits = 0;
        target_chunks = 0;
    }
    dred_bitrate = IMIN(target_dred_bitrate, oaci_bits_to_bitrate(max_dred_bits, st->Fs, frame_size));
    /* If we can't afford enough bits, don't bother with DRED at all. */
    if (target_chunks < 2)
        dred_bitrate = 0;
    st->dred_q0 = q0;
    st->dred_dQ = dQ;
    st->dred_qmax = qmax;
    st->dred_target_chunks = target_chunks;
    return dred_bitrate;
}
#endif

static oac_int32 oaci_user_bitrate_to_bitrate(OacEncoder *st, int frame_size, int max_data_bytes) {
    oac_int32 max_bitrate, user_bitrate;
    if (!frame_size) frame_size = st->Fs/400;
    max_bitrate = oaci_bits_to_bitrate(max_data_bytes*8, st->Fs, frame_size);
    user_bitrate = st->user_bitrate_bps;
    /* Lossless coding needs as much rate as the signal takes, so by default
       (and always without lossy fallback) the bit-rate setting is ignored. */
    if (st->application == OAC_APPLICATION_LOSSLESS && (user_bitrate == OAC_AUTO || !st->lossy_fallback))
        user_bitrate = OAC_BITRATE_MAX;
    if (user_bitrate == OAC_AUTO)
        user_bitrate = 60*st->Fs/frame_size + st->Fs*st->channels;
    else if (user_bitrate == OAC_BITRATE_MAX) {
        /* As much rate as this configuration could ever need, i.e. the lossless
           bound. This scales with sampling rate, frame size and channel count,
           and only reaches OAC_SIZE_MAX for a 20 ms, 256-channel, 96 kHz frame. */
        user_bitrate = oaci_bits_to_bitrate(
            oaci_max_frame_bytes(frame_size, st->Fs, st->channels)*8, st->Fs, frame_size);
    }
    return IMIN(user_bitrate, max_bitrate);
}

#ifndef DISABLE_FLOAT_API
void oaci_downmix_float(const void *_x, oac_val32 *y, int subframe, int offset, int c1, int c2, int C) {
    const float *x;
    int j;

    x = (const float *)_x;
    for (j = 0; j < subframe; j++)
        y[j] = FLOAT2SIG(x[(j + offset)*C + c1]);
    if (c2 > -1) {
        for (j = 0; j < subframe; j++)
            y[j] += FLOAT2SIG(x[(j + offset)*C + c2]);
    } else if (c2 == -2) {
        int c;
        for (c = 1; c < C; c++) {
            for (j = 0; j < subframe; j++)
                y[j] += FLOAT2SIG(x[(j + offset)*C + c]);
        }
    }
# ifndef FIXED_POINT
    /* Cap signal to +6 dBFS to avoid problems in the analysis. */
    for (j = 0; j < subframe; j++) {
        if (y[j] < -65536.f) y[j] = -65536.f;
        if (y[j] >  65536.f) y[j] =  65536.f;
        if (oaci_celt_isnan(y[j])) y[j] = 0;
    }
# endif
}
#endif

void oaci_downmix_int(const void *_x, oac_val32 *y, int subframe, int offset, int c1, int c2, int C) {
    const oac_int16 *x;
    int j;

    x = (const oac_int16 *)_x;
    for (j = 0; j < subframe; j++)
        y[j] = INT16TOSIG(x[(j + offset)*C + c1]);
    if (c2 > -1) {
        for (j = 0; j < subframe; j++)
            y[j] += INT16TOSIG(x[(j + offset)*C + c2]);
    } else if (c2 == -2) {
        int c;
        for (c = 1; c < C; c++) {
            for (j = 0; j < subframe; j++)
                y[j] += INT16TOSIG(x[(j + offset)*C + c]);
        }
    }
}

void oaci_downmix_int24(const void *_x, oac_val32 *y, int subframe, int offset, int c1, int c2, int C) {
    const oac_int32 *x;
    int j;

    x = (const oac_int32 *)_x;
    for (j = 0; j < subframe; j++)
        y[j] = INT24TOSIG(x[(j + offset)*C + c1]);
    if (c2 > -1) {
        for (j = 0; j < subframe; j++)
            y[j] += INT24TOSIG(x[(j + offset)*C + c2]);
    } else if (c2 == -2) {
        int c;
        for (c = 1; c < C; c++) {
            for (j = 0; j < subframe; j++)
                y[j] += INT24TOSIG(x[(j + offset)*C + c]);
        }
    }
}

oac_int32 oaci_frame_size_select(int application, oac_int32 frame_size, int variable_duration, oac_int32 Fs) {
    int new_size;
    if (frame_size < Fs/400)
        return -1;
    if (variable_duration == OAC_FRAMESIZE_ARG)
        new_size = frame_size;
    else if (variable_duration >= OAC_FRAMESIZE_2_5_MS && variable_duration <= OAC_FRAMESIZE_120_MS) {
        /* The OAC_FRAMESIZE_* values map one-to-one onto oaci_frame_dur[], which
           is also what the ToC F field steps over, so the two can never drift
           apart. Fs/400 is a whole number at every supported sampling rate. */
        new_size = oaci_frame_dur[variable_duration - OAC_FRAMESIZE_2_5_MS]*(Fs/400);
    } else
        return -1;
    if (new_size > frame_size)
        return -1;
    /* Every legal duration below is at most 6*Fs/50 (120 ms), so a caller
       passing a frame_size large enough to overflow the multiplications
       that follow can only be trying to smuggle through an out-of-range
       value: new_size can't legitimately reach here already bigger than
       Fs itself, so reject it before the overflow-prone checks run. */
    if (new_size > Fs)
        return -1;
    if (400*new_size != Fs   && 200*new_size != Fs   && 100*new_size != Fs
        && 50*new_size != Fs   &&  25*new_size != Fs   &&  50*new_size != 3*Fs
        && 50*new_size != 4*Fs &&  50*new_size != 6*Fs)
        return -1;
    if (application == OAC_APPLICATION_RESTRICTED_SILK && new_size < Fs/100)
        return -1;
    return new_size;
}

oac_val16 oaci_compute_stereo_width(const oac_res *pcm, int frame_size, oac_int32 Fs, StereoWidthState *mem) {
    oac_val32 xx, xy, yy;
    oac_val16 sqrt_xx, sqrt_yy;
    oac_val16 qrrt_xx, qrrt_yy;
    int frame_rate;
    int i;
    oac_val16 short_alpha;
#ifdef FIXED_POINT
    int shift = oaci_celt_ilog2(frame_size) - 2;
#endif
    frame_rate = Fs/frame_size;
    short_alpha = MULT16_16(25, Q15ONE)/IMAX(50, frame_rate);
    xx = xy = yy = 0;
    /* Unroll by 4. The frame size is always a multiple of 4 *except* for
       2.5 ms frames at 12 kHz. Since this setting is very rare (and very
       stupid), we just discard the last two samples. */
    for (i = 0; i < frame_size - 3; i += 4) {
        oac_val32 pxx = 0;
        oac_val32 pxy = 0;
        oac_val32 pyy = 0;
        oac_val16 x, y;
        x = RES2VAL16(pcm[2*i]);
        y = RES2VAL16(pcm[2*i + 1]);
        pxx = SHR32(MULT16_16(x, x), 2);
        pxy = SHR32(MULT16_16(x, y), 2);
        pyy = SHR32(MULT16_16(y, y), 2);
        x = RES2VAL16(pcm[2*i + 2]);
        y = RES2VAL16(pcm[2*i + 3]);
        pxx += SHR32(MULT16_16(x, x), 2);
        pxy += SHR32(MULT16_16(x, y), 2);
        pyy += SHR32(MULT16_16(y, y), 2);
        x = RES2VAL16(pcm[2*i + 4]);
        y = RES2VAL16(pcm[2*i + 5]);
        pxx += SHR32(MULT16_16(x, x), 2);
        pxy += SHR32(MULT16_16(x, y), 2);
        pyy += SHR32(MULT16_16(y, y), 2);
        x = RES2VAL16(pcm[2*i + 6]);
        y = RES2VAL16(pcm[2*i + 7]);
        pxx += SHR32(MULT16_16(x, x), 2);
        pxy += SHR32(MULT16_16(x, y), 2);
        pyy += SHR32(MULT16_16(y, y), 2);

        xx += SHR32(pxx, shift);
        xy += SHR32(pxy, shift);
        yy += SHR32(pyy, shift);
    }
#ifndef FIXED_POINT
    if (!(xx < 1e9f) || oaci_celt_isnan(xx) || !(yy < 1e9f) || oaci_celt_isnan(yy)) {
        xy = xx = yy = 0;
    }
#endif
    mem->XX += MULT16_32_Q15(short_alpha, xx - mem->XX);
    /*mem->XY += MULT16_32_Q15(short_alpha, xy-mem->XY);*/
    /* Rewritten to avoid overflows on abrupt sign change. */
    mem->XY = MULT16_32_Q15(Q15ONE - short_alpha, mem->XY) + MULT16_32_Q15(short_alpha, xy);
    mem->YY += MULT16_32_Q15(short_alpha, yy - mem->YY);
    mem->XX = MAX32(0, mem->XX);
    mem->XY = MAX32(0, mem->XY);
    mem->YY = MAX32(0, mem->YY);
    if (MAX32(mem->XX, mem->YY) > QCONST16(8e-4f, 18)) {
        oac_val16 corr;
        oac_val16 ldiff;
        oac_val16 width;
        sqrt_xx = oaci_celt_sqrt(mem->XX);
        sqrt_yy = oaci_celt_sqrt(mem->YY);
        qrrt_xx = oaci_celt_sqrt(sqrt_xx);
        qrrt_yy = oaci_celt_sqrt(sqrt_yy);
        /* Inter-channel correlation */
        mem->XY = MIN32(mem->XY, sqrt_xx*sqrt_yy);
        corr = SHR32(oaci_frac_div32(mem->XY, EPSILON + MULT16_16(sqrt_xx, sqrt_yy)), 16);
        /* Approximate loudness difference */
        ldiff = MULT16_16(Q15ONE, ABS16(qrrt_xx - qrrt_yy))/(EPSILON + qrrt_xx + qrrt_yy);
        width = MULT16_16_Q15(MIN16(Q15ONE, oaci_celt_sqrt(QCONST32(1.f, 30) - MULT16_16(corr, corr))), ldiff);
        /* Smoothing over one second */
        mem->smoothed_width += (width - mem->smoothed_width)/frame_rate;
        /* Peak follower */
        mem->max_follower = MAX16(mem->max_follower - QCONST16(.02f, 15)/frame_rate, mem->smoothed_width);
    }
    /*printf("%f %f %f %f %f ", corr/(float)Q15ONE, ldiff/(float)Q15ONE, width/(float)Q15ONE, mem->smoothed_width/(float)Q15ONE, mem->max_follower/(float)Q15ONE);*/
    return EXTRACT16(MIN32(Q15ONE, MULT16_16(20, mem->max_follower)));
}

static int oaci_decide_fec(int useInBandFEC, int PacketLoss_perc, int last_fec, int mode, int *bandwidth, oac_int32 rate) {
    int orig_bandwidth;
    if (!useInBandFEC || PacketLoss_perc == 0 || mode == MODE_CELT_ONLY)
        return 0;
    orig_bandwidth = *bandwidth;
    for (;;) {
        oac_int32 hysteresis;
        oac_int32 LBRR_rate_thres_bps;
        /* Compute threshold for using FEC at the current bandwidth setting */
        LBRR_rate_thres_bps = fec_thresholds[2*(*bandwidth - OAC_BANDWIDTH_NARROWBAND)];
        hysteresis = fec_thresholds[2*(*bandwidth - OAC_BANDWIDTH_NARROWBAND) + 1];
        if (last_fec == 1) LBRR_rate_thres_bps -= hysteresis;
        if (last_fec == 0) LBRR_rate_thres_bps += hysteresis;
        LBRR_rate_thres_bps = silk_SMULWB( silk_MUL( LBRR_rate_thres_bps,
            125 - silk_min( PacketLoss_perc, 25 )), SILK_FIX_CONST( 0.01, 16 ));
        /* If loss <= 5%, we look at whether we have enough rate to enable FEC.
           If loss > 5%, we decrease the bandwidth until we can enable FEC. */
        if (rate > LBRR_rate_thres_bps)
            return 1;
        else if (PacketLoss_perc <= 5)
            return 0;
        else if (*bandwidth > OAC_BANDWIDTH_NARROWBAND)
            (*bandwidth)--;
        else
            break;
    }
    /* Couldn't find any bandwidth to enable FEC, keep original bandwidth. */
    *bandwidth = orig_bandwidth;
    return 0;
}

static int oaci_compute_silk_rate_for_hybrid(int rate, int bandwidth, int frame20ms, int vbr, int fec, int channels) {
    int entry;
    int i;
    int N;
    int silk_rate;
    static const int rate_table[][5] = {
        /*  |total| |-------- SILK------------|
         |-- No FEC -| |--- FEC ---|
                     10ms   20ms   10ms   20ms */
        {    0,     0,     0,     0,     0},
        {12000, 10000, 10000, 11000, 11000},
        {16000, 13500, 13500, 15000, 15000},
        {20000, 16000, 16000, 18000, 18000},
        {24000, 18000, 18000, 21000, 21000},
        {32000, 22000, 22000, 28000, 28000},
        {64000, 38000, 38000, 50000, 50000}
    };
    /* Do the allocation per-channel. */
    rate /= channels;
    entry = 1 + frame20ms + 2*fec;
    N = sizeof(rate_table)/sizeof(rate_table[0]);
    for (i = 1; i < N; i++) {
        if (rate_table[i][0] > rate) break;
    }
    if (i == N) {
        silk_rate = rate_table[i - 1][entry];
        /* For now, just give 50% of the extra bits to SILK. */
        silk_rate += (rate - rate_table[i - 1][0])/2;
    } else {
        oac_int32 lo, hi, x0, x1;
        lo = rate_table[i - 1][entry];
        hi = rate_table[i][entry];
        x0 = rate_table[i - 1][0];
        x1 = rate_table[i][0];
        silk_rate = (lo*(x1 - rate) + hi*(rate - x0))/(x1 - x0);
    }
    if (!vbr) {
        /* Tiny boost to SILK for CBR. We should probably tune this better. */
        silk_rate += 100;
    }
    if (bandwidth == OAC_BANDWIDTH_SUPERWIDEBAND)
        silk_rate += 300;
    silk_rate *= channels;
    /* Small adjustment for stereo (calibrated for 32 kb/s, haven't tried other bitrates). */
    if (channels == 2 && rate >= 12000)
        silk_rate -= 1000;
    return silk_rate;
}

/* Returns the equivalent bitrate corresponding to 20 ms frames,
   complexity 10 VBR operation. */
static oac_int32 oaci_compute_equiv_rate(oac_int32 bitrate, int channels,
                                    int frame_rate, int vbr, int mode, int complexity, int loss) {
    oac_int32 equiv;
    equiv = bitrate;
    /* Take into account overhead from smaller frames. */
    if (frame_rate > 50)
        equiv -= (40*channels + 20)*(frame_rate - 50);
    /* CBR is about a 8% penalty for both SILK and CELT. */
    if (!vbr)
        equiv -= equiv/12;
    /* Complexity makes about 10% difference (from 0 to 10) in general. */
    equiv = equiv*(90 + complexity)/100;
    if (mode == MODE_SILK_ONLY || mode == MODE_HYBRID) {
        /* SILK complexity 0-1 uses the non-delayed-decision NSQ, which
           costs about 20%. */
        if (complexity < 2)
            equiv = equiv*4/5;
        equiv -= equiv*loss/(6*loss + 10);
    } else if (mode == MODE_CELT_ONLY) {
        /* CELT complexity 0-4 doesn't have the pitch filter, which costs
           about 10%. */
        if (complexity < 5)
            equiv = equiv*9/10;
    } else {
        /* Mode not known yet */
        /* Half the SILK loss*/
        equiv -= equiv*loss/(12*loss + 20);
    }
    return equiv;
}

int oaci_is_digital_silence(const oac_res* pcm, int frame_size, int channels, int lsb_depth) {
    int silence = 0;
    oac_val32 sample_max = 0;
#ifdef MLP_TRAINING
    return 0;
#endif
    sample_max = celt_maxabs_res(pcm, frame_size*channels);

#ifdef FIXED_POINT
    silence = (sample_max == 0);
    (void)lsb_depth;
#else
    silence = (sample_max <= (oac_val16) 1/(1<<lsb_depth));
#endif

    return silence;
}

#ifdef FIXED_POINT
static oac_val32 oaci_compute_frame_energy(const oac_res *pcm, int frame_size, int channels, int arch) {
    int i;
    oac_val32 sample_max;
    int max_shift;
    int shift;
    oac_val32 energy = 0;
    int len = frame_size*channels;
    (void)arch;
    /* Max amplitude in the signal */
    sample_max = RES2INT16(celt_maxabs_res(pcm, len));

    /* Compute the right shift required in the MAC to avoid an overflow */
    max_shift = oaci_celt_ilog2(len);
    shift = IMAX(0, (oaci_celt_ilog2(1 + sample_max)<<1) + max_shift - 28);

    /* Compute the energy */
    for (i = 0; i < len; i++)
        energy += SHR32(MULT16_16(RES2INT16(pcm[i]), RES2INT16(pcm[i])), shift);

    /* Normalize energy by the frame size and left-shift back to the original position */
    energy /= len;
    energy = SHL32(energy, shift);

    return energy;
}
#else
static oac_val32 oaci_compute_frame_energy(const oac_val16 *pcm, int frame_size, int channels, int arch) {
    int len = frame_size*channels;
    return oaci_celt_inner_prod(pcm, pcm, len, arch)/len;
}
#endif

/* Decides if DTX should be turned on (=1) or off (=0) */
static int oaci_decide_dtx_mode(oac_int activity,            /* indicates if this frame contains speech/music */
                           int *nb_no_activity_ms_Q1,    /* number of consecutive milliseconds with no activity, in Q1 */
                           int frame_size_ms_Q1          /* number of milliseconds in this update, in Q1 */
                           ) {
    if (!activity) {
        /* The number of consecutive DTX frames should be within the allowed bounds.
           Note that the allowed bound is defined in the SILK headers and assumes 20 ms
           frames. As this function can be called with any frame length, a conversion to
           milliseconds is done before the comparisons. */
        (*nb_no_activity_ms_Q1) += frame_size_ms_Q1;
        if (*nb_no_activity_ms_Q1 > NB_SPEECH_FRAMES_BEFORE_DTX*20*2) {
            if (*nb_no_activity_ms_Q1 <= (NB_SPEECH_FRAMES_BEFORE_DTX + MAX_CONSECUTIVE_DTX)*20*2)
                /* Valid frame for DTX! */
                return 1;
            else
                (*nb_no_activity_ms_Q1) = NB_SPEECH_FRAMES_BEFORE_DTX*20*2;
        }
    } else
        (*nb_no_activity_ms_Q1) = 0;

    return 0;
}

/* Smallest ToC this encoder could possibly emit for a frame of this size.
   Every packet needs room for at least this much before anything is written.

   The frame count only changes the answer for standard mono/stereo, where one
   frame fits in a single byte but a split one needs the extended byte; every
   other configuration already needs two or three bytes whatever the count, so
   ambisonics and >2 channels do not have to be spelled out here. SILK codes up
   to 60 ms in one frame and CELT up to 20 ms, so anything longer than 60 ms is
   always split, and 40/60 ms is split whenever CELT is the only option. */
static int oaci_min_toc_bytes(const OacEncoder *st, int frame_size) {
    int min_frames = 1;
    if (frame_size > 3*st->Fs/50
        || (frame_size > st->Fs/50
            && (st->application == OAC_APPLICATION_RESTRICTED_LOWDELAY
                || st->application == OAC_APPLICATION_RESTRICTED_CELT
                || st->user_forced_mode == MODE_CELT_ONLY)))
        min_frames = 2;
    return oaci_toc_bytes(min_frames, st->format, st->channels);
}

static int oaci_compute_redundancy_bytes(oac_int32 max_data_bytes, oac_int32 bitrate_bps, int frame_rate, int channels) {
    int redundancy_bytes_cap;
    int redundancy_bytes;
    oac_int32 redundancy_rate;
    int base_bits;
    oac_int32 available_bits;
    base_bits = (40*channels + 20);

    /* Equivalent rate for 5 ms frames. */
    redundancy_rate = bitrate_bps + base_bits*(200 - frame_rate);
    /* For VBR, further increase the bitrate if we can afford it. It's pretty short
       and we'll avoid artefacts. */
    redundancy_rate = 3*redundancy_rate/2;
    redundancy_bytes = redundancy_rate/1600;

    /* Compute the max rate we can use given CBR or VBR with cap.
       available_bits can now be as large as 8*(OAC_SIZE_MAX+1), so the *240
       needs a 64-bit intermediate. The result is a byte count that is then
       clamped to 257, so the truncation to int is safe. */
    available_bits = max_data_bytes*8 - 2*base_bits;
    redundancy_bytes_cap = (int)IMIN((oac_int64)257,
        ((oac_int64)available_bits*240/(240 + 48000/frame_rate) + base_bits)/8);
    redundancy_bytes = IMIN(redundancy_bytes, redundancy_bytes_cap);
    /* It we can't get enough bits for redundancy to be worth it, rely on the decoder PLC. */
    if (redundancy_bytes > 4 + 8*channels)
        redundancy_bytes = IMIN(257, redundancy_bytes);
    else
        redundancy_bytes = 0;
    return redundancy_bytes;
}

static oac_int32 oac_encode_frame_native(OacEncoder *st, const oac_res *pcm, int frame_size,
    unsigned char *data, oac_int32 max_data_bytes,
    int float_api, int lsb_depth, int first_frame,
#ifdef ENABLE_DRED
    oac_int32 dred_bitrate_bps,
#endif
#ifndef DISABLE_FLOAT_API
    AnalysisInfo *analysis_info,
#endif
    int is_silence, int redundancy, int celt_to_silk, int prefill,
    oac_int32 equiv_rate, int to_celt, int olac_allowed);

oac_int32 oac_encode_native(OacEncoder *st, const oac_res *pcm, int frame_size,
                            unsigned char *data, oac_int32 out_data_bytes, int lsb_depth,
                            const void *analysis_pcm, oac_int32 analysis_size, int c1, int c2,
                            int analysis_channels, downmix_func oaci_downmix, int float_api) {
    void *silk_enc = NULL;
    CELTEncoder *celt_enc = NULL;
    int i;
    int ret = 0;
    int prefill = 0;
    int redundancy = 0;
    int celt_to_silk = 0;
    int to_celt = 0;
    int voice_est; /* Probability of voice in Q7 */
    oac_int32 equiv_rate;
    int frame_rate;
    oac_int32 max_rate; /* Max bitrate we're allowed to use */
    int curr_bandwidth;
    oac_int32 max_data_bytes; /* Max number of bytes we're allowed to use */
    int min_toc_bytes;        /* Smallest ToC we could possibly emit */
    oac_int32 cbr_bytes = -1;
    oac_val16 stereo_width;
    const CELTMode *celt_mode = NULL;
#ifndef DISABLE_FLOAT_API
    AnalysisInfo analysis_info;
    int analysis_read_pos_bak = -1;
    int analysis_read_subframe_bak = -1;
#endif
    int is_silence = 0;
#ifdef ENABLE_DRED
    oac_int32 dred_bitrate_bps;
#endif
    ALLOC_STACK;

    /* Just avoid insane packet sizes here, but the real bounds are applied later on. */
    max_data_bytes = IMIN(OAC_SIZE_MAX*6, out_data_bytes);

    st->rangeFinal = 0;
    if (frame_size <= 0 || max_data_bytes <= 0) {
        RESTORE_STACK;
        return OAC_BAD_ARG;
    }
    /* Lossless frames are not split into multi-frame packets (yet): all the
       sub-frames would have to fit, or all be coded with CELT. */
    if (st->application == OAC_APPLICATION_LOSSLESS && frame_size > st->Fs/50) {
        RESTORE_STACK;
        return OAC_BAD_ARG;
    }

    /* The ToC can be up to three bytes, and the low-bitrate path below writes
       it unconditionally, so a buffer too small to hold even that has to be
       rejected here rather than overrun later. 100 ms is no longer a
       representable duration, so the old guard for it is gone. */
    min_toc_bytes = oaci_min_toc_bytes(st, frame_size);
    if (max_data_bytes < min_toc_bytes) {
        RESTORE_STACK;
        return OAC_BUFFER_TOO_SMALL;
    }

    if (st->application != OAC_APPLICATION_RESTRICTED_CELT)
        silk_enc = (char*)st + st->silk_enc_offset;
    if (st->application != OAC_APPLICATION_RESTRICTED_SILK)
        celt_enc = (CELTEncoder*)((char*)st + st->celt_enc_offset);

    lsb_depth = IMIN(lsb_depth, st->lsb_depth);

    if (st->application != OAC_APPLICATION_RESTRICTED_SILK)
        celt_encoder_ctl(celt_enc, CELT_GET_MODE(&celt_mode));
    is_silence = oaci_is_digital_silence(pcm, frame_size, st->channels, lsb_depth);
#ifndef DISABLE_FLOAT_API
    analysis_info.valid = 0;
# ifdef FIXED_POINT
    if (st->silk_mode.complexity >= 10 && st->Fs >= 16000 && st->Fs <= 48000
        && st->application != OAC_APPLICATION_RESTRICTED_SILK)
# else
    if (st->silk_mode.complexity >= 7 && st->Fs >= 16000 && st->Fs <= 48000
        && st->application != OAC_APPLICATION_RESTRICTED_SILK)
# endif
    {
        analysis_read_pos_bak = st->analysis.read_pos;
        analysis_read_subframe_bak = st->analysis.read_subframe;
        oaci_run_analysis(&st->analysis, celt_mode, analysis_pcm, analysis_size, frame_size,
             c1, c2, analysis_channels, st->Fs,
             lsb_depth, oaci_downmix, &analysis_info);
    } else if (st->analysis.initialized) {
        oaci_tonality_analysis_reset(&st->analysis);
    }
#else
    (void)analysis_pcm;
    (void)analysis_size;
    (void)c1;
    (void)c2;
    (void)analysis_channels;
    (void)oaci_downmix;
#endif

    /* Reset voice_ratio if this frame is not silent or if analysis is disabled.
     * Otherwise, preserve voice_ratio from the last non-silent frame */
    if (!is_silence)
        st->voice_ratio = -1;
#ifndef DISABLE_FLOAT_API
    st->detected_bandwidth = 0;
    if (analysis_info.valid) {
        int analysis_bandwidth;
        if (st->signal_type == OAC_AUTO) {
            float prob;
            if (st->prev_mode == 0)
                prob = analysis_info.music_prob;
            else if (st->prev_mode == MODE_CELT_ONLY)
                prob = analysis_info.music_prob_max;
            else
                prob = analysis_info.music_prob_min;
            st->voice_ratio = (int)floor(.5 + 100*(1 - prob));
        }

        analysis_bandwidth = analysis_info.bandwidth;
        if (analysis_bandwidth <= 12)
            st->detected_bandwidth = OAC_BANDWIDTH_NARROWBAND;
        else if (analysis_bandwidth <= 14)
            st->detected_bandwidth = OAC_BANDWIDTH_MEDIUMBAND;
        else if (analysis_bandwidth <= 16)
            st->detected_bandwidth = OAC_BANDWIDTH_WIDEBAND;
        else if (analysis_bandwidth <= 18)
            st->detected_bandwidth = OAC_BANDWIDTH_SUPERWIDEBAND;
        else
            st->detected_bandwidth = OAC_BANDWIDTH_FULLBAND;
    }
#else
    st->voice_ratio = -1;
#endif

    /* Track the peak signal energy */
#ifndef DISABLE_FLOAT_API
    if (!analysis_info.valid || analysis_info.activity_probability > DTX_ACTIVITY_THRESHOLD)
#endif
    {
        if (!is_silence) {
            st->peak_signal_energy = MAX32(MULT16_32_Q15(QCONST16(0.999f, 15), st->peak_signal_energy),
                oaci_compute_frame_energy(pcm, frame_size, st->channels, st->arch));
        }
    }
    if (st->channels == 2 && st->force_channels != 1)
        stereo_width = oaci_compute_stereo_width(pcm, frame_size, st->Fs, &st->width_mem);
    else
        stereo_width = 0;
    st->bitrate_bps = oaci_user_bitrate_to_bitrate(st, frame_size, max_data_bytes);

    frame_rate = st->Fs/frame_size;
    if (!st->use_vbr) {
        cbr_bytes = IMIN((oaci_bitrate_to_bits(st->bitrate_bps, st->Fs, frame_size) + 4)/8, max_data_bytes);
        st->bitrate_bps = oaci_bits_to_bitrate(cbr_bytes*8, st->Fs, frame_size);
        /* Make sure we provide at least the ToC to avoid failing. */
        max_data_bytes = IMAX(min_toc_bytes, cbr_bytes);
    }
#ifdef ENABLE_DRED
    /* Allocate some of the bits to DRED if needed. */
    dred_bitrate_bps = oaci_compute_dred_bitrate(st, st->bitrate_bps, frame_size);
    st->bitrate_bps -= dred_bitrate_bps;
#endif
    /* Without lossy fallback the only acceptable output is the lossless frame,
       so a buffer that cannot hold anything is an error, not a 'PLC' frame. */
    if (st->application == OAC_APPLICATION_LOSSLESS && !st->lossy_fallback
        && max_data_bytes < oaci_toc_bytes(1, st->format, st->channels) + 2) {
        RESTORE_STACK;
        return OAC_BUFFER_TOO_SMALL;
    }
    if (max_data_bytes < oaci_toc_bytes(1, st->format, st->channels) + 2
        || st->bitrate_bps < 3*frame_rate*8
        || (frame_rate < 50 && (max_data_bytes*(oac_int32)frame_rate < 300 || st->bitrate_bps < 2400))) {
        /*If the space is too low to do something useful, emit 'PLC' frames.*/
        int tocmode = st->mode;
        int bw = st->bandwidth == 0 ? OAC_BANDWIDTH_NARROWBAND : st->bandwidth;
        int nb_multiframes = 1;
        unsigned char base_toc;

        if (tocmode == 0)
            tocmode = MODE_SILK_ONLY;
        /* With a single byte to spend we cannot afford the extended ToC that
           splitting a long frame would need, and only SILK can code 40 or
           60 ms in one frame. The budget to test is max_data_bytes, not the
           caller's buffer: in CBR a one-byte rate target can come out of a
           large buffer, and splitting the frame there would overshoot the
           target. max_data_bytes is never below min_toc_bytes, so a value of
           one already implies the standard format, at most two channels and a
           frame no longer than 60 ms. */
        if (max_data_bytes == 1 && frame_rate < 50)
            tocmode = MODE_SILK_ONLY;
        /* oaci_validate_config() rejects SILK and hybrid above two channels,
           so signalling either here would produce a packet our own parser
           throws out. CELT is the only mode defined for these layouts. */
        if (frame_rate > 100 || st->format == OAC_FORMAT_AMBISONICS
            || st->stream_channels > 2)
            tocmode = MODE_CELT_ONLY;
        /* 40 ms -> 2 x 20 ms if in CELT_ONLY or HYBRID mode */
        if (frame_rate == 25 && tocmode != MODE_SILK_ONLY) {
            frame_rate = 50;
            nb_multiframes = 2;
        }

        /* >= 60 ms frames */
        if (frame_rate <= 16) {
            /* 1 x 60 ms, 2 x 40 ms, 2 x 60 ms. The mode was settled above; do
               not force SILK back on here, since the channel layout may have
               ruled it out. */
            if (tocmode == MODE_SILK_ONLY) {
                nb_multiframes = frame_rate <= 12 ? 2 : 1;
                frame_rate = frame_rate == 12 ? 25 : 16;
            } else {
                /* 3 x 20 ms, 4 x 20 ms or 6 x 20 ms, all representable. */
                nb_multiframes = 50/frame_rate;
                frame_rate = 50;
            }
        }

        if (tocmode == MODE_SILK_ONLY && bw > OAC_BANDWIDTH_WIDEBAND)
            bw = OAC_BANDWIDTH_WIDEBAND;
        else if (tocmode == MODE_CELT_ONLY && bw < OAC_BANDWIDTH_WIDEBAND)
            bw = OAC_BANDWIDTH_WIDEBAND;
        else if (tocmode == MODE_HYBRID && bw <= OAC_BANDWIDTH_SUPERWIDEBAND)
            bw = OAC_BANDWIDTH_SUPERWIDEBAND;

        base_toc = oaci_gen_toc(tocmode, frame_rate, bw);
        /* Read the duration back out of the ToC we just built rather than
           deriving it from frame_rate, which is rounded down for 60 ms. */
        ret = oaci_write_toc(base_toc, nb_multiframes, 0, 0, st->format, st->stream_channels,
                             oaci_toc_samples_per_frame(base_toc, 400), data);
        if (ret < 0) {
            RESTORE_STACK;
            return OAC_INTERNAL_ERROR;
        }

        max_data_bytes = IMAX(max_data_bytes, ret);

        if (!st->use_vbr) {
            ret = oac_packet_pad(data, ret, max_data_bytes);
            if (ret == OAC_OK)
                ret = max_data_bytes;
            else
                ret = OAC_INTERNAL_ERROR;
        }
        RESTORE_STACK;
        return ret;
    }
    max_rate = oaci_bits_to_bitrate(max_data_bytes*8, st->Fs, frame_size);

    /* Equivalent 20-ms rate for mode/channel/bandwidth decisions */
    equiv_rate = oaci_compute_equiv_rate(st->bitrate_bps, st->channels, st->Fs/frame_size,
          st->use_vbr, 0, st->silk_mode.complexity, st->silk_mode.packetLossPercentage);

    if (st->signal_type == OAC_SIGNAL_VOICE)
        voice_est = 127;
    else if (st->signal_type == OAC_SIGNAL_MUSIC)
        voice_est = 0;
    else if (st->voice_ratio >= 0) {
        voice_est = st->voice_ratio*327>>8;
        /* For AUDIO, never be more than 90% confident of having speech */
        if (st->application == OAC_APPLICATION_AUDIO)
            voice_est = IMIN(voice_est, 115);
    } else if (st->application == OAC_APPLICATION_VOIP)
        voice_est = 115;
    else
        voice_est = 48;

    if (st->force_channels != OAC_AUTO && st->channels == 2) {
        st->stream_channels = st->force_channels;
    } else {
#ifdef FUZZING
        (void)stereo_music_threshold;
        (void)stereo_voice_threshold;
        /* Random mono/stereo decision */
        if (st->channels == 2 && (rand()&0x1F) == 0)
            st->stream_channels = 3 - st->stream_channels;
#else
        /* Rate-dependent mono-stereo decision */
        if (st->channels == 2) {
            oac_int32 stereo_threshold;
            stereo_threshold = stereo_music_threshold
                               + ((voice_est*voice_est*(stereo_voice_threshold - stereo_music_threshold))>>14);
            if (st->stream_channels == 2)
                stereo_threshold -= 1000;
            else
                stereo_threshold += 1000;
            st->stream_channels = (equiv_rate > stereo_threshold) ? 2 : 1;
        } else {
            st->stream_channels = st->channels;
        }
#endif
    }
    if (st->application == OAC_APPLICATION_LOSSLESS)
        st->stream_channels = st->channels;
    /* Update equivalent rate for channels decision. */
    equiv_rate = oaci_compute_equiv_rate(st->bitrate_bps, st->stream_channels, st->Fs/frame_size,
          st->use_vbr, 0, st->silk_mode.complexity, st->silk_mode.packetLossPercentage);

    /* Allow SILK DTX if DTX is enabled but the generalized DTX cannot be used,
       e.g. because of the complexity setting or sample rate. */
#ifndef DISABLE_FLOAT_API
    st->silk_mode.useDTX = st->use_dtx && !(analysis_info.valid || is_silence);
#else
    st->silk_mode.useDTX = st->use_dtx && !is_silence;
#endif

    /* Mode selection depending on application and signal type */
    if (st->application == OAC_APPLICATION_RESTRICTED_SILK) {
        st->mode = MODE_SILK_ONLY;
    } else if (st->application == OAC_APPLICATION_RESTRICTED_LOWDELAY
               || st->application == OAC_APPLICATION_RESTRICTED_CELT
               || st->application == OAC_APPLICATION_LOSSLESS) {
        st->mode = MODE_CELT_ONLY;
    } else if (st->user_forced_mode == OAC_AUTO) {
#ifdef FUZZING
        (void)stereo_width;
        (void)mode_thresholds;
        /* Random mode switching */
        if ((rand()&0xF) == 0) {
            if ((rand()&0x1) == 0)
                st->mode = MODE_CELT_ONLY;
            else
                st->mode = MODE_SILK_ONLY;
        } else {
            if (st->prev_mode == MODE_CELT_ONLY)
                st->mode = MODE_CELT_ONLY;
            else
                st->mode = MODE_SILK_ONLY;
        }
#else
        oac_int32 mode_voice, mode_music;
        oac_int32 threshold;

        /* Interpolate based on stereo width */
        mode_voice = (oac_int32)(MULT16_32_Q15(Q15ONE - stereo_width, mode_thresholds[0][0])
                                 + MULT16_32_Q15(stereo_width, mode_thresholds[1][0]));
        mode_music = (oac_int32)(MULT16_32_Q15(Q15ONE - stereo_width, mode_thresholds[1][1])
                                 + MULT16_32_Q15(stereo_width, mode_thresholds[1][1]));
        /* Interpolate based on speech/music probability */
        threshold = mode_music + ((voice_est*voice_est*(mode_voice - mode_music))>>14);
        /* Bias towards SILK for VoIP because of some useful features */
        if (st->application == OAC_APPLICATION_VOIP)
            threshold += 8000;

        /*printf("%f %d\n", stereo_width/(float)Q15ONE, threshold);*/
        /* Hysteresis */
        if (st->prev_mode == MODE_CELT_ONLY)
            threshold -= 4000;
        else if (st->prev_mode > 0)
            threshold += 4000;

        st->mode = (equiv_rate >= threshold) ? MODE_CELT_ONLY: MODE_SILK_ONLY;

        /* When FEC is enabled and there's enough packet loss, use SILK.
           Unless the FEC is set to 2, in which case we don't switch to SILK if we're confident we have music. */
        if (st->silk_mode.useInBandFEC && st->silk_mode.packetLossPercentage > (128 - voice_est)>>4
            && (st->fec_config != 2 || voice_est > 25))
            st->mode = MODE_SILK_ONLY;
        /* When encoding voice and DTX is enabled but the generalized DTX cannot be used,
           use SILK in order to make use of its DTX. */
        if (st->silk_mode.useDTX && voice_est > 100)
            st->mode = MODE_SILK_ONLY;
#endif

        /* If max_data_bytes represents less than 6 kb/s, switch to CELT-only mode */
        if (max_data_bytes < oaci_bitrate_to_bits(frame_rate > 50 ? 9000 : 6000, st->Fs, frame_size)/8)
            st->mode = MODE_CELT_ONLY;
    } else {
        st->mode = st->user_forced_mode;
    }

    /* Override the chosen mode to make sure we meet the requested frame size */
    if (st->mode != MODE_CELT_ONLY && frame_size < st->Fs/100) {
        celt_assert(st->application != OAC_APPLICATION_RESTRICTED_SILK);
        st->mode = MODE_CELT_ONLY;
    }
    if (st->lfe && st->application != OAC_APPLICATION_RESTRICTED_SILK)
        st->mode = MODE_CELT_ONLY;
    /* SILK only codes one or two channels, so everything wider (ambisonics at
       every order, and surround) is CELT-only. oaci_validate_config() rejects
       the other modes at parse time for these layouts. */
    if (st->format == OAC_FORMAT_AMBISONICS || st->stream_channels > 2)
        st->mode = MODE_CELT_ONLY;

    if (st->prev_mode > 0 && st->format != OAC_FORMAT_AMBISONICS
        && ((st->mode != MODE_CELT_ONLY && st->prev_mode == MODE_CELT_ONLY)
            || (st->mode == MODE_CELT_ONLY && st->prev_mode != MODE_CELT_ONLY))) {
        redundancy = 1;
        celt_to_silk = (st->mode != MODE_CELT_ONLY);
        if (!celt_to_silk) {
            /* Switch to SILK/hybrid if frame size is 10 ms or more*/
            if (frame_size >= st->Fs/100) {
                st->mode = st->prev_mode;
                to_celt = 1;
            } else {
                redundancy = 0;
            }
        }
    }

    /* When encoding multiframes, we can ask for a switch to CELT only in the last frame. This switch
     * is processed above as the requested mode shouldn't interrupt stereo->mono transition. */
    if (st->stream_channels == 1 && st->prev_channels == 2 && st->silk_mode.toMono == 0
        && st->mode != MODE_CELT_ONLY && st->prev_mode != MODE_CELT_ONLY) {
        /* Delay stereo->mono transition by two frames so that SILK can do a smooth oaci_downmix */
        st->silk_mode.toMono = 1;
        st->stream_channels = 2;
    } else {
        st->silk_mode.toMono = 0;
    }

    /* Update equivalent rate with mode decision. */
    equiv_rate = oaci_compute_equiv_rate(st->bitrate_bps, st->stream_channels, st->Fs/frame_size,
          st->use_vbr, st->mode, st->silk_mode.complexity, st->silk_mode.packetLossPercentage);

    if (st->mode != MODE_CELT_ONLY && st->prev_mode == MODE_CELT_ONLY) {
        silk_EncControlStruct dummy;
        oaci_silk_InitEncoder( silk_enc, st->channels, st->arch, &dummy);
        prefill = 1;
    }

    /* Automatic (rate-dependent) bandwidth selection */
    if (st->mode == MODE_CELT_ONLY || st->first || st->silk_mode.allowBandwidthSwitch) {
        const oac_int32 *voice_bandwidth_thresholds, *music_bandwidth_thresholds;
        oac_int32 bandwidth_thresholds[8];
        int bandwidth = OAC_BANDWIDTH_FULLBAND;

        if (st->channels == 2 && st->force_channels != 1) {
            voice_bandwidth_thresholds = stereo_voice_bandwidth_thresholds;
            music_bandwidth_thresholds = stereo_music_bandwidth_thresholds;
        } else {
            voice_bandwidth_thresholds = mono_voice_bandwidth_thresholds;
            music_bandwidth_thresholds = mono_music_bandwidth_thresholds;
        }
        /* Interpolate bandwidth thresholds depending on voice estimation */
        for (i = 0; i < 8; i++) {
            bandwidth_thresholds[i] = music_bandwidth_thresholds[i]
                                      + ((voice_est*voice_est
                                          *(voice_bandwidth_thresholds[i] - music_bandwidth_thresholds[i]))>>14);
        }
        do {
            int threshold, hysteresis;
            threshold = bandwidth_thresholds[2*(bandwidth - OAC_BANDWIDTH_MEDIUMBAND)];
            hysteresis = bandwidth_thresholds[2*(bandwidth - OAC_BANDWIDTH_MEDIUMBAND) + 1];
            if (!st->first) {
                if (st->auto_bandwidth >= bandwidth)
                    threshold -= hysteresis;
                else
                    threshold += hysteresis;
            }
            if (equiv_rate >= threshold)
                break;
        } while (--bandwidth > OAC_BANDWIDTH_NARROWBAND);
        /* We don't use mediumband anymore, except when explicitly requested or during
           mode transitions. */
        if (bandwidth == OAC_BANDWIDTH_MEDIUMBAND)
            bandwidth = OAC_BANDWIDTH_WIDEBAND;
        st->bandwidth = st->auto_bandwidth = bandwidth;
        /* Prevents any transition to SWB/FB until the SILK layer has fully
           switched to WB mode and turned the variable LP filter off */
        if (!st->first && st->mode != MODE_CELT_ONLY && !st->silk_mode.inWBmodeWithoutVariableLP
            && st->bandwidth > OAC_BANDWIDTH_WIDEBAND)
            st->bandwidth = OAC_BANDWIDTH_WIDEBAND;
    }

    if (st->bandwidth > st->max_bandwidth)
        st->bandwidth = st->max_bandwidth;

    if (st->user_bandwidth != OAC_AUTO)
        st->bandwidth = st->user_bandwidth;

    /* This prevents us from using hybrid at unsafe CBR/max rates */
    if (st->mode != MODE_CELT_ONLY && max_rate < 15000) {
        st->bandwidth = IMIN(st->bandwidth, OAC_BANDWIDTH_WIDEBAND);
    }

    /* Prevents Oac from wasting bits on frequencies that are above
       the Nyquist rate of the input signal */
    if (st->Fs <= 24000 && st->bandwidth > OAC_BANDWIDTH_SUPERWIDEBAND)
        st->bandwidth = OAC_BANDWIDTH_SUPERWIDEBAND;
    if (st->Fs <= 16000 && st->bandwidth > OAC_BANDWIDTH_WIDEBAND)
        st->bandwidth = OAC_BANDWIDTH_WIDEBAND;
    if (st->Fs <= 12000 && st->bandwidth > OAC_BANDWIDTH_MEDIUMBAND)
        st->bandwidth = OAC_BANDWIDTH_MEDIUMBAND;
    if (st->Fs <= 8000 && st->bandwidth > OAC_BANDWIDTH_NARROWBAND)
        st->bandwidth = OAC_BANDWIDTH_NARROWBAND;
#ifndef DISABLE_FLOAT_API
    /* Use detected bandwidth to reduce the encoded bandwidth. */
    if (st->detected_bandwidth && st->user_bandwidth == OAC_AUTO) {
        int min_detected_bandwidth;
        /* Makes bandwidth detection more conservative just in case the detector
           gets it wrong when we could have coded a high bandwidth transparently.
           When operating in SILK/hybrid mode, we don't go below wideband to avoid
           more complicated switches that require redundancy. */
        if (equiv_rate <= 18000*st->stream_channels && st->mode == MODE_CELT_ONLY)
            min_detected_bandwidth = OAC_BANDWIDTH_NARROWBAND;
        else if (equiv_rate <= 24000*st->stream_channels && st->mode == MODE_CELT_ONLY)
            min_detected_bandwidth = OAC_BANDWIDTH_MEDIUMBAND;
        else if (equiv_rate <= 30000*st->stream_channels)
            min_detected_bandwidth = OAC_BANDWIDTH_WIDEBAND;
        else if (equiv_rate <= 44000*st->stream_channels)
            min_detected_bandwidth = OAC_BANDWIDTH_SUPERWIDEBAND;
        else
            min_detected_bandwidth = OAC_BANDWIDTH_FULLBAND;

        st->detected_bandwidth = IMAX(st->detected_bandwidth, min_detected_bandwidth);
        st->bandwidth = IMIN(st->bandwidth, st->detected_bandwidth);
    }
#endif
    st->silk_mode.LBRR_coded = oaci_decide_fec(st->silk_mode.useInBandFEC, st->silk_mode.packetLossPercentage,
          st->silk_mode.LBRR_coded, st->mode, &st->bandwidth, equiv_rate);
    if (st->application != OAC_APPLICATION_RESTRICTED_SILK)
        celt_encoder_ctl(celt_enc, OAC_SET_LSB_DEPTH(lsb_depth));

    /* CELT mode doesn't support narrowband/mediumband in OAC, use wideband instead */
    if (st->mode == MODE_CELT_ONLY && st->bandwidth < OAC_BANDWIDTH_WIDEBAND)
        st->bandwidth = OAC_BANDWIDTH_WIDEBAND;
    /* Wideband is the narrowest bandwidth a CELT ToC can signal, so an LFE
       stream has to be coded as such for the decoder to read the same number
       of bands; its allocation leaves the upper bands empty anyway. */
    if (st->lfe)
        st->bandwidth = OAC_BANDWIDTH_WIDEBAND;

    curr_bandwidth = st->bandwidth;

    if (st->application == OAC_APPLICATION_RESTRICTED_SILK && curr_bandwidth > OAC_BANDWIDTH_WIDEBAND)
        st->bandwidth = curr_bandwidth = OAC_BANDWIDTH_WIDEBAND;
    /* Lossless coding is always full-band, and so is its lossy fallback. */
    if (st->application == OAC_APPLICATION_LOSSLESS)
        st->bandwidth = curr_bandwidth = OAC_BANDWIDTH_FULLBAND;
    /* Chooses the appropriate mode for speech
     * NEVER* switch to/from CELT-only mode here as this will invalidate some assumptions */
    if (st->mode == MODE_SILK_ONLY && curr_bandwidth > OAC_BANDWIDTH_WIDEBAND)
        st->mode = MODE_HYBRID;
    if (st->mode == MODE_HYBRID && curr_bandwidth <= OAC_BANDWIDTH_WIDEBAND)
        st->mode = MODE_SILK_ONLY;
    /* At very low bitrates, the hybrid rate split can leave CELT with less than
       its minimum bitrate (500 b/s), in which case CELT's OAC_SET_BITRATE
       would fail and CELT would run uncontrolled. Use SILK-only instead. */
    if (st->mode == MODE_HYBRID) {
        oac_int32 silk_rate;
        silk_rate = oaci_compute_silk_rate_for_hybrid(st->bitrate_bps, curr_bandwidth,
              st->Fs == 50*frame_size, st->use_vbr, st->silk_mode.LBRR_coded,
              st->stream_channels);
        if (st->bitrate_bps - silk_rate <= 500) {
            st->mode = MODE_SILK_ONLY;
            st->bandwidth = curr_bandwidth = OAC_BANDWIDTH_WIDEBAND;
        }
    }

    /* Can't support higher than >60 ms frames, and >20 ms when in Hybrid or CELT-only modes */
    if ((frame_size > st->Fs/50 && (st->mode != MODE_SILK_ONLY)) || frame_size > 3*st->Fs/50) {
        int enc_frame_size;
        int nb_frames;
        VARDECL(unsigned char, tmp_data);
        VARDECL(OacRepacketizer, rp);
        int max_header_bytes;
        int size_bytes;
        int toc_bytes_single;
        oac_int32 repacketize_len;
        oac_int32 max_len_sum;
        oac_int32 tmp_data_size;
        oac_int32 tot_size = 0;
        unsigned char *curr_data;
        int tmp_len;
        int dtx_count = 0;
        int bak_to_mono;

        if (st->mode == MODE_SILK_ONLY) {
            /* SILK codes up to 60 ms natively, so we only get here for 80 and
               120 ms. */
            if (frame_size == 2*st->Fs/25) /* 80 ms -> 2x 40 ms */
                enc_frame_size = st->Fs/25;
            else {                         /* 120 ms -> 2x 60 ms */
                celt_assert(frame_size == 3*st->Fs/25);
                enc_frame_size = 3*st->Fs/50;
            }
        } else
            enc_frame_size = st->Fs/50;

        nb_frames = frame_size/enc_frame_size;
        /* Every count we can reach here is one the F field can signal, but the
           ToC has no way to express e.g. 5 frames, so fail loudly rather than
           emit something unparseable. */
        if (oaci_frames_to_F(oaci_dur_index(enc_frame_size*400/st->Fs), nb_frames) < 0) {
            celt_assert(0);
            RESTORE_STACK;
            return OAC_BAD_ARG;
        }

#ifndef DISABLE_FLOAT_API
        if (analysis_read_pos_bak != -1) {
            /* Reset analysis position to the beginning of the first frame so we
               can use it one frame at a time. */
            st->analysis.read_pos = analysis_read_pos_bak;
            st->analysis.read_subframe = analysis_read_subframe_bak;
        }
#endif

        /* In CBR mode, max_data_bytes already accounts for the bitrate, so
           there is no need to go back to the size of the caller's buffer
           here. The packet size cap is applied just below. */
        repacketize_len = max_data_bytes;
        {
            oac_int32 max_frame_bytes = oaci_max_frame_bytes(enc_frame_size, st->Fs, st->channels);
            int toc_bytes_multi = oaci_toc_bytes(nb_frames, st->format, st->channels);
            repacketize_len = IMIN(repacketize_len,
                nb_frames * max_frame_bytes + toc_bytes_multi + (nb_frames - 1)*3);

            /* Worst case: VBR, i.e. an explicit length for every frame but the
               last on top of the one to three ToC bytes. */
            size_bytes = oaci_size_bytes(IMIN(repacketize_len, max_frame_bytes));
            max_header_bytes = toc_bytes_multi + (nb_frames - 1)*size_bytes;
            repacketize_len = IMIN(repacketize_len, nb_frames * max_frame_bytes + max_header_bytes);
            /* Every sub-packet we hand to the repacketizer carries a ToC of its
               own, which is two or three bytes for ambisonics and surround, not
               the single byte a mono or stereo packet happens to use. */
            toc_bytes_single = oaci_toc_bytes(1, st->format, st->channels);
        }
        max_len_sum = nb_frames*toc_bytes_single + repacketize_len - max_header_bytes;

        /* The scratch buffer only ever holds what we actually ask the frame
           encoder for, and that is curr_max below, not max_len_sum. Sizing it
           from max_len_sum would put a multi-megabyte VLA on the stack as soon
           as the channel count is high. Keep this in sync with curr_max. */
        tmp_data_size = nb_frames*IMIN(oaci_bitrate_to_bits(st->bitrate_bps, st->Fs, enc_frame_size)/8,
                                       max_len_sum/nb_frames);
#ifdef ENABLE_DRED
        tmp_data_size += oaci_bitrate_to_bits(dred_bitrate_bps, st->Fs, frame_size)/8;
#endif
        tmp_data_size = IMAX(nb_frames*toc_bytes_single, IMIN(max_len_sum, tmp_data_size));
        ALLOC(tmp_data, tmp_data_size, unsigned char);
        curr_data = tmp_data;
        ALLOC(rp, 1, OacRepacketizer);
        oac_repacketizer_init(rp);


        bak_to_mono = st->silk_mode.toMono;
        if (bak_to_mono)
            st->force_channels = 1;
        else
            st->prev_channels = st->stream_channels;

        for (i = 0; i < nb_frames; i++) {
            int first_frame;
            int frame_to_celt;
            int frame_redundancy;
            oac_int32 curr_max;
            /* Attempt DRED encoding until we have a non-DTX frame. In case of DTX refresh,
               that allows for DRED not to be in the first frame. */
            first_frame = (i == 0) || (i == dtx_count);
            st->silk_mode.toMono = 0;
            st->nonfinal_frame = i < (nb_frames - 1);

            /* When switching from SILK/Hybrid to CELT, only ask for a switch at the last frame */
            frame_to_celt = to_celt && i == nb_frames - 1;
            frame_redundancy = redundancy && (frame_to_celt || (!to_celt && i == 0));

            curr_max = IMIN(oaci_bitrate_to_bits(st->bitrate_bps, st->Fs, enc_frame_size)/8, max_len_sum/nb_frames);
#ifdef ENABLE_DRED
            curr_max = IMIN(curr_max,
                (max_len_sum - oaci_bitrate_to_bits(dred_bitrate_bps, st->Fs, frame_size)/8)/nb_frames);
            if (first_frame) curr_max += oaci_bitrate_to_bits(dred_bitrate_bps, st->Fs, frame_size)/8;
#endif
            curr_max = IMIN(max_len_sum - tot_size, curr_max);
#ifndef DISABLE_FLOAT_API
            if (analysis_read_pos_bak != -1) {
                /* Get analysis for current frame. */
                oaci_tonality_get_info(&st->analysis, &analysis_info, enc_frame_size);
            }
#endif
            is_silence = oaci_is_digital_silence(pcm + i*(st->channels*enc_frame_size), enc_frame_size, st->channels,
            lsb_depth);

            tmp_len = oac_encode_frame_native(st, pcm + i*(st->channels*enc_frame_size), enc_frame_size, curr_data,
            curr_max, float_api, lsb_depth, first_frame,
#ifdef ENABLE_DRED
                    dred_bitrate_bps,
#endif
#ifndef DISABLE_FLOAT_API
                    &analysis_info,
#endif
                    is_silence, frame_redundancy, celt_to_silk, prefill,
                    equiv_rate, frame_to_celt, 0
                );
            if (tmp_len < 0) {
                RESTORE_STACK;
                return OAC_INTERNAL_ERROR;
            } else if (tmp_len == oaci_toc_bytes(1, st->format, st->stream_channels)) {
                /* A DTX frame is just its ToC, which is one to three bytes. */
                dtx_count++;
            }
            ret = oac_repacketizer_cat(rp, curr_data, tmp_len);

            if (ret < 0) {
                RESTORE_STACK;
                return OAC_INTERNAL_ERROR;
            }
            tot_size += tmp_len;
            curr_data += tmp_len;
        }
        ret = oac_repacketizer_out_range_impl(rp, 0, nb_frames, data, repacketize_len, 0,
        !st->use_vbr && (dtx_count != nb_frames), NULL, 0);
        if (ret < 0) {
            ret = OAC_INTERNAL_ERROR;
        }
        st->silk_mode.toMono = bak_to_mono;
        RESTORE_STACK;
        return ret;
    } else {
        ret = oac_encode_frame_native(st, pcm, frame_size, data, max_data_bytes, float_api, lsb_depth, 1,
#ifdef ENABLE_DRED
                dred_bitrate_bps,
#endif
#ifndef DISABLE_FLOAT_API
                &analysis_info,
#endif
                is_silence, redundancy, celt_to_silk, prefill,
                equiv_rate, to_celt, 1
            );
        RESTORE_STACK;
        return ret;
    }
}

/* Whether a lossy application should try coding this CELT frame losslessly,
   which is worth it whenever that is cheaper than the lossy target. Only when
   OLAC can represent what CELT would code (48 kHz, full-band, mono or stereo
   coded as is), not on the inactive frames of a DTX stream, and not right
   after a frame coded with CELT's comb prefilter, whose TDAC memory is that
   of the prefiltered signal and cannot be handed over. The attempt can cost
   as much as coding the frame with CELT, hence only at the highest
   complexities, and digital silence takes fewer bytes as a CELT frame. */
static int oaci_try_olac(const OacEncoder *st, CELTEncoder *celt_enc, int bandwidth, int activity, int is_silence) {
    oac_int32 prefilter = 0;
    if (st->application == OAC_APPLICATION_VOIP || st->application == OAC_APPLICATION_RESTRICTED_SILK)
        return 0;
    if (st->silk_mode.complexity < 8 || is_silence)
        return 0;
    if (st->Fs != 48000 || bandwidth != OAC_BANDWIDTH_FULLBAND || st->format != OAC_FORMAT_STANDARD
        || st->channels > MAX_CHANNELS || st->stream_channels != st->channels)
        return 0;
    /* With DTX, the inactive frames (including the periodic refreshes) have to
       be CELT frames: the decoder's comfort noise is generated from the band
       energies of the last CELT frame it decoded. */
    if (st->use_dtx && !activity)
        return 0;
#ifdef ENABLE_DRED
    if (st->dred_duration > 0)
        return 0;
#endif
    if (!st->prev_olac)
        celt_encoder_ctl(celt_enc, CELT_GET_PREFILTER_ACTIVE(&prefilter));
    return !prefilter;
}

/* Codes a frame with OLAC in place of CELT. Returns the payload size (without
   the ToC), or OAC_BUFFER_TOO_SMALL if it does not fit in max_bytes, in which
   case the OLAC state is left as it was. */
static int oaci_olac_encode_frame(OacEncoder *st, CELTEncoder *celt_enc, const oac_res *pcm_buf,
                                  int frame_size, int lsb_depth, unsigned char *data, int max_bytes) {
    OlacEncoder *olac_enc = (OlacEncoder*)((char*)st + st->olac_enc_offset);
    int shift = 24 - lsb_depth;
    int ret;
    int i;
    VARDECL(oac_int32, pcm_int32);
    SAVE_STACK;

    ALLOC(pcm_int32, frame_size*st->channels, oac_int32);
    for (i = 0; i < frame_size*st->channels; i++) {
        /* Clip at +/-2.0 like CELT does, before the conversion (which what
           lies beyond would overflow), then round to the input's depth so that
           OLAC sees the zero LSBs even after the high-pass filter or when
           coming from the float API. */
        oac_res x = MAX32(MIN32(pcm_buf[i], INT24TORES(16777216)), -INT24TORES(16777216));
        oac_int32 v = OLAC_PSHR32(RES2INT24(x), shift);
        pcm_int32[i] = OLAC_SHL32(IMIN(v, (1<<(24 - shift)) - 1), shift);
    }
    if (!st->prev_olac) {
        /* First OLAC frame since CELT last ran: continue from CELT's overlap
           and pre-emphasis memories so that the switch is seamless. */
        celt_sig preemph[MAX_CHANNELS];
        celt_sig tdac[MAX_CHANNELS*HALF_OVERLAP];
        int c;
        celt_encoder_ctl(celt_enc, CELT_GET_PREEMPHASIS(preemph));
        celt_encoder_ctl(celt_enc, CELT_GET_TDAC_MEM(tdac));
        olac_encoder_init(olac_enc, st->channels, st->Fs);
        oaci_celt_to_olac_mem(preemph, tdac, st->channels, olac_enc->pmem, &olac_enc->tdac_mem[0][0]);
        for (c = 0; c < st->channels; c++)
            olac_enc->mem_modulo[c] = MOD(olac_enc->pmem[c], PREEMPH_MOD);
    }
    ret = olac_encode(olac_enc, pcm_int32, frame_size, data, max_bytes);
    if (ret > 0)
        st->rangeFinal = olac_enc->rng;
    RESTORE_STACK;
    return ret;
}

static oac_int32 oac_encode_frame_native(OacEncoder *st, const oac_res *pcm, int frame_size,
                                         unsigned char *data, oac_int32 orig_max_data_bytes,
                                         int float_api, int lsb_depth, int first_frame,
#ifdef ENABLE_DRED
                                         oac_int32 dred_bitrate_bps,
#endif
#ifndef DISABLE_FLOAT_API
                                         AnalysisInfo *analysis_info,
#endif
                                         int is_silence, int redundancy, int celt_to_silk, int prefill,
                                         oac_int32 equiv_rate, int to_celt, int olac_allowed) {
    void *silk_enc = NULL;
    CELTEncoder *celt_enc = NULL;
    const CELTMode *celt_mode = NULL;
    int i;
    int ret = 0;
    int max_data_bytes;
    /* Size of the ToC this frame will need. Every reservation below is in
       terms of this rather than the 1 byte a mono/stereo packet happens to
       use, since ambisonics and surround need two or three. */
    int toc_bytes;
    oac_int32 nBytes;
    ec_enc enc;
    int bits_target;
    int start_band = 0;
    int redundancy_bytes = 0; /* Number of bytes to use for redundancy frame */
    int nb_compr_bytes;
    oac_uint32 redundant_rng = 0;
    int cutoff_Hz;
    int hp_freq_smth1;
    oac_val16 HB_gain;
    int apply_padding;
    int olac = 0;
    int frame_rate;
    int curr_bandwidth;
    int delay_compensation;
    int total_buffer;
    oac_int activity = VAD_NO_DECISION;
    VARDECL(oac_res, pcm_buf);
    VARDECL(oac_res, tmp_prefill);
    SAVE_STACK;

    max_data_bytes = IMIN(orig_max_data_bytes, OAC_SIZE_MAX + 1);
    st->rangeFinal = 0;
    if (st->application != OAC_APPLICATION_RESTRICTED_CELT)
        silk_enc = (char*)st + st->silk_enc_offset;
    if (st->application != OAC_APPLICATION_RESTRICTED_SILK) {
        celt_enc = (CELTEncoder*)((char*)st + st->celt_enc_offset);
        celt_encoder_ctl(celt_enc, CELT_GET_MODE(&celt_mode));
    }
    curr_bandwidth = st->bandwidth;
    if (st->application == OAC_APPLICATION_RESTRICTED_LOWDELAY || st->application == OAC_APPLICATION_RESTRICTED_CELT
        || st->application == OAC_APPLICATION_RESTRICTED_SILK || st->application == OAC_APPLICATION_LOSSLESS)
        delay_compensation = 0;
    else
        /* Zero for ambisonics and for anything above two channels; see
           oac_encoder_init(). */
        delay_compensation = st->delay_compensation;
    total_buffer = delay_compensation;

    frame_rate = st->Fs/frame_size;

    if (is_silence) {
        activity = !is_silence;
    }
#ifndef DISABLE_FLOAT_API
    else if (analysis_info->valid) {
        activity = analysis_info->activity_probability >= DTX_ACTIVITY_THRESHOLD;
        if (!activity) {
            /* Mark as active if this noise frame is sufficiently loud */
            oac_val32 noise_energy = oaci_compute_frame_energy(pcm, frame_size, st->channels, st->arch);
            activity = st->peak_signal_energy < (PSEUDO_SNR_THRESHOLD*noise_energy);
        }
    }
#endif
    else if (st->mode == MODE_CELT_ONLY) {
        oac_val32 noise_energy = oaci_compute_frame_energy(pcm, frame_size, st->channels, st->arch);
        /* Boosting peak energy a bit because we didn't just average the active frames. */
        activity = st->peak_signal_energy < (QCONST16(PSEUDO_SNR_THRESHOLD, 0)*(oac_val64)HALF32(noise_energy));
    }

    /* For the first frame at a new SILK bandwidth */
    if (st->silk_bw_switch) {
        redundancy = 1;
        celt_to_silk = 1;
        st->silk_bw_switch = 0;
        /* Do a prefill without resetting the sampling rate control. */
        prefill = 2;
    }

    /* If we decided to go with CELT, make sure redundancy is off, no matter what
       we decided earlier. */
    if (st->mode == MODE_CELT_ONLY)
        redundancy = 0;

    if (redundancy) {
        redundancy_bytes = oaci_compute_redundancy_bytes(max_data_bytes, st->bitrate_bps, frame_rate, st->stream_channels);
        if (redundancy_bytes == 0)
            redundancy = 0;
    }
    if (st->application == OAC_APPLICATION_RESTRICTED_SILK) {
        redundancy = 0;
        redundancy_bytes = 0;
    }

    toc_bytes = oaci_toc_bytes(1, st->format, st->stream_channels);

    /* printf("%d %d %d %d\n", st->bitrate_bps, st->stream_channels, st->mode, curr_bandwidth); */
    bits_target = IMIN(8*(max_data_bytes - redundancy_bytes), oaci_bitrate_to_bits(st->bitrate_bps, st->Fs, frame_size))
                  - 8*toc_bytes;

    data += toc_bytes;

    oaci_ec_enc_init(&enc, data, max_data_bytes - toc_bytes);

    ALLOC(pcm_buf, (total_buffer + frame_size)*st->channels, oac_res);
    OAC_COPY(pcm_buf, &st->delay_buffer[(st->encoder_buffer - total_buffer)*st->channels], total_buffer*st->channels);

    if (st->mode == MODE_CELT_ONLY)
        hp_freq_smth1 = silk_LSHIFT( oaci_silk_lin2log( VARIABLE_HP_MIN_CUTOFF_HZ ), 8 );
    else
        hp_freq_smth1 = ((silk_encoder*)silk_enc)->state_Fxx[0].sCmn.variable_HP_smth1_Q15;

    st->variable_HP_smth2_Q15 = silk_SMLAWB( st->variable_HP_smth2_Q15,
          hp_freq_smth1 - st->variable_HP_smth2_Q15, SILK_FIX_CONST( VARIABLE_HP_SMTH_COEF2, 16 ));

    /* convert from log scale to Hertz */
    cutoff_Hz = oaci_silk_log2lin( silk_RSHIFT( st->variable_HP_smth2_Q15, 8 ));

    if (st->application == OAC_APPLICATION_VOIP) {
        oaci_hp_cutoff(pcm, cutoff_Hz, &pcm_buf[total_buffer*st->channels], st->hp_mem, frame_size, st->channels, st->Fs,
        st->arch);

#ifdef ENABLE_OSCE_TRAINING_DATA
        /* write out high pass filtered clean signal*/
        static FILE *fout = NULL;
        if (fout == NULL) {
            fout = fopen("clean_hp.s16", "wb");
        }

        {
            int idx;
            oac_int16 tmp;
            for (idx = 0; idx < frame_size; idx++) {
                tmp = (oac_int16) (32768*pcm_buf[total_buffer + idx] + 0.5f);
                fwrite(&tmp, sizeof(tmp), 1, fout);
            }
        }
#endif
    } else if (st->application == OAC_APPLICATION_LOSSLESS) {
        /* Any filtering would defeat the purpose. */
        OAC_COPY(&pcm_buf[total_buffer*st->channels], pcm, frame_size*st->channels);
    } else {
        oaci_dc_reject(pcm, 3, &pcm_buf[total_buffer*st->channels], st->hp_mem, frame_size, st->channels, st->Fs);
    }
#ifndef FIXED_POINT
    if (float_api) {
        oac_val32 sum;
        sum = oaci_celt_inner_prod(&pcm_buf[total_buffer*st->channels], &pcm_buf[total_buffer*st->channels],
        frame_size*st->channels, st->arch);
        /* This should filter out both NaNs and ridiculous signals that could
           cause NaNs further down. */
        if (!(sum < 1e9f) || oaci_celt_isnan(sum)) {
            OAC_CLEAR(&pcm_buf[total_buffer*st->channels], frame_size*st->channels);
            OAC_CLEAR(st->hp_mem, 2*st->channels);
        }
    }
#else
    (void)float_api;
#endif

    if (st->prev_olac) {
        /* Resume CELT from where OLAC left off, before it codes anything
           (including the CELT->SILK redundancy below). */
        OlacEncoder *olac_enc = (OlacEncoder*)((char*)st + st->olac_enc_offset);
        celt_sig preemph[MAX_CHANNELS];
        celt_sig tdac[MAX_CHANNELS*HALF_OVERLAP];
        oaci_olac_to_celt_mem(olac_enc->pmem, &olac_enc->tdac_mem[0][0], st->channels, olac_enc->last_ctz,
                              preemph, tdac);
        /* Going from OLAC to CELT is a CELT reset, here and in the decoder:
           nothing CELT remembers from before the OLAC frames (band energies,
           prefilter history) is used again. What survives is what OLAC hands
           over, and the last 2.5 ms of input for the analysis to look back
           on, which the decoder has too (its first CELT frame starts there). */
        celt_encoder_ctl(celt_enc, OAC_RESET_STATE);
        celt_encoder_ctl(celt_enc, CELT_SET_PREEMPHASIS(preemph));
        celt_encoder_ctl(celt_enc, CELT_SET_TDAC_MEM(tdac));
        celt_encoder_ctl(celt_enc, CELT_SET_LOOKBACK(st->olac_lookback));
    }

#ifdef ENABLE_DRED
    /* Compute the DRED features. Needs to be before SILK because of DTX. */
    if (st->dred_duration > 0 && st->dred_encoder.loaded) {
        int frame_size_400Hz;
        /* DRED Encoder */
        oaci_dred_compute_latents( &st->dred_encoder, &pcm_buf[total_buffer*st->channels], frame_size, total_buffer,
        st->arch );
        frame_size_400Hz = frame_size*400/st->Fs;
        OAC_MOVE(&st->activity_mem[frame_size_400Hz], st->activity_mem, 4*DRED_MAX_FRAMES - frame_size_400Hz);
        for (i = 0; i < frame_size_400Hz; i++)
            st->activity_mem[i] = activity;
    } else {
        st->dred_encoder.latents_buffer_fill = 0;
        OAC_CLEAR(st->activity_mem, 4*DRED_MAX_FRAMES);
    }
#endif

    /* SILK processing */
    HB_gain = Q15ONE;
    if (st->mode != MODE_CELT_ONLY && st->channels <= 2) {
        oac_int32 total_bitRate, celt_rate;
        const oac_res *pcm_silk;

        /* Distribute bits between SILK and CELT */
        total_bitRate = oaci_bits_to_bitrate(bits_target, st->Fs, frame_size);
        if (st->mode == MODE_HYBRID) {
            /* Base rate for SILK */
            st->silk_mode.bitRate = oaci_compute_silk_rate_for_hybrid(total_bitRate,
                  curr_bandwidth, st->Fs == 50*frame_size, st->use_vbr, st->silk_mode.LBRR_coded,
                  st->stream_channels);
            if (!st->energy_masking) {
                /* Increasingly attenuate high band when it gets allocated fewer bits */
                celt_rate = total_bitRate - st->silk_mode.bitRate;
                HB_gain = Q15ONE - SHR32(oaci_celt_exp2(-celt_rate*QCONST16(1.f/1024, 10)), 1);
            }
        } else {
            /* SILK gets all bits */
            st->silk_mode.bitRate = total_bitRate;
        }

        /* Surround masking for SILK */
        if (st->energy_masking && st->use_vbr && !st->lfe) {
            oac_val32 mask_sum = 0;
            celt_glog masking_depth;
            oac_int32 rate_offset;
            int c;
            int end = 17;
            oac_int16 srate = 16000;
            if (st->bandwidth == OAC_BANDWIDTH_NARROWBAND) {
                end = 13;
                srate = 8000;
            } else if (st->bandwidth == OAC_BANDWIDTH_MEDIUMBAND) {
                end = 15;
                srate = 12000;
            }
            for (c = 0; c < st->channels; c++) {
                for (i = 0; i < end; i++) {
                    celt_glog mask;
                    mask = MAXG(MING(st->energy_masking[21*c + i],
                        GCONST(.5f)), -GCONST(2.0f));
                    if (mask > 0)
                        mask = HALF32(mask);
                    mask_sum += mask;
                }
            }
            /* Conservative rate reduction, we cut the masking in half */
            masking_depth = mask_sum/end*st->channels;
            masking_depth += GCONST(.2f);
            rate_offset = (oac_int32)PSHR32(MULT16_16(srate, SHR32(masking_depth, DB_SHIFT - 10)), 10);
            rate_offset = MAX32(rate_offset, -2*st->silk_mode.bitRate/3);
            /* Split the rate change between the SILK and CELT part for hybrid. */
            if (st->bandwidth == OAC_BANDWIDTH_SUPERWIDEBAND || st->bandwidth == OAC_BANDWIDTH_FULLBAND)
                st->silk_mode.bitRate += 3*rate_offset/5;
            else
                st->silk_mode.bitRate += rate_offset;
        }

        st->silk_mode.payloadSize_ms = 1000*frame_size/st->Fs;
        st->silk_mode.nChannelsAPI = st->channels;
        st->silk_mode.nChannelsInternal = st->stream_channels;
        if (curr_bandwidth == OAC_BANDWIDTH_NARROWBAND) {
            st->silk_mode.desiredInternalSampleRate = 8000;
        } else if (curr_bandwidth == OAC_BANDWIDTH_MEDIUMBAND) {
            st->silk_mode.desiredInternalSampleRate = 12000;
        } else {
            celt_assert( st->mode == MODE_HYBRID || curr_bandwidth == OAC_BANDWIDTH_WIDEBAND );
            st->silk_mode.desiredInternalSampleRate = 16000;
        }
        if (st->mode == MODE_HYBRID) {
            /* Don't allow bandwidth reduction at lowest bitrates in hybrid mode */
            st->silk_mode.minInternalSampleRate = 16000;
        } else {
            st->silk_mode.minInternalSampleRate = 8000;
        }

        st->silk_mode.maxInternalSampleRate = 16000;
        if (st->mode == MODE_SILK_ONLY) {
            oac_int32 effective_max_rate = oaci_bits_to_bitrate(max_data_bytes*8, st->Fs, frame_size);
            if (frame_rate > 50)
                effective_max_rate = effective_max_rate*2/3;
            if (effective_max_rate < 8000) {
                st->silk_mode.maxInternalSampleRate = 12000;
                st->silk_mode.desiredInternalSampleRate = IMIN(12000, st->silk_mode.desiredInternalSampleRate);
            }
            if (effective_max_rate < 7000) {
                st->silk_mode.maxInternalSampleRate = 8000;
                st->silk_mode.desiredInternalSampleRate = IMIN(8000, st->silk_mode.desiredInternalSampleRate);
            }
#ifdef ENABLE_QEXT
            /* At 96 kHz, we don't have the input resampler to do 8 or 12 kHz. */
            if (st->Fs == 96000) st->silk_mode.maxInternalSampleRate = st->silk_mode.desiredInternalSampleRate = 16000;
#endif
        }

        st->silk_mode.useCBR = !st->use_vbr;

        /* Call SILK encoder for the low band */

        /* Max bits for SILK, counting ToC, redundancy bytes, and optionally redundancy. */
        st->silk_mode.maxBits = IMIN(max_data_bytes - toc_bytes, SILK_MAX_BYTES)*8;
        if (redundancy && redundancy_bytes >= 2) {
            /* Counting 1 bit for redundancy position and 20 bits for flag+size (only for hybrid). */
            st->silk_mode.maxBits -= redundancy_bytes*8 + 1;
            if (st->mode == MODE_HYBRID)
                st->silk_mode.maxBits -= 20;
        }
        if (st->silk_mode.useCBR) {
            /* When we're in CBR mode, but we have non-SILK data to encode, switch SILK to VBR with cap to
               save on complexity. Any variations will be absorbed by CELT and/or DRED and we can still
               produce a constant bitrate without wasting bits. */
#ifdef ENABLE_DRED
            if (st->mode == MODE_HYBRID || dred_bitrate_bps > 0)
#else
            if (st->mode == MODE_HYBRID)
#endif
            {
                /* Allow SILK to steal up to 25% of the remaining bits */
                oac_int32 other_bits = IMAX(0, st->silk_mode.maxBits - st->silk_mode.bitRate*frame_size/st->Fs);
                st->silk_mode.maxBits = IMAX(0, st->silk_mode.maxBits - other_bits*3/4);
                st->silk_mode.useCBR = 0;
            }
        } else {
            /* Constrained VBR. */
            if (st->mode == MODE_HYBRID) {
                /* Compute SILK bitrate corresponding to the max total bits available */
                oac_int32 maxBitRate = oaci_compute_silk_rate_for_hybrid(oaci_bits_to_bitrate(st->silk_mode.maxBits, st->Fs, frame_size),
                    curr_bandwidth, st->Fs == 50*frame_size, st->use_vbr, st->silk_mode.LBRR_coded,
                    st->stream_channels);
                st->silk_mode.maxBits = oaci_bitrate_to_bits(maxBitRate, st->Fs, frame_size);
            }
        }

        if (prefill && st->application != OAC_APPLICATION_RESTRICTED_SILK) {
            oac_int32 zero = 0;
            int prefill_offset;
            /* Use a smooth onset for the SILK prefill to avoid the encoder trying to encode
               a discontinuity. The exact location is what we need to avoid leaving any "gap"
               in the audio when mixing with the redundant CELT frame. Here we can afford to
               overwrite st->delay_buffer because the only thing that uses it before it gets
               rewritten is tmp_prefill[] and even then only the part after the ramp really
               gets used (rather than sent to the encoder and discarded) */
            prefill_offset = st->channels*(st->encoder_buffer - st->delay_compensation - st->Fs/400);
            oaci_gain_fade(st->delay_buffer + prefill_offset, st->delay_buffer + prefill_offset,
                  0, Q15ONE, celt_mode->overlap, st->Fs/400, st->channels, celt_mode->window, st->Fs);
            OAC_CLEAR(st->delay_buffer, prefill_offset);
            pcm_silk = st->delay_buffer;
            oaci_silk_Encode( silk_enc, &st->silk_mode, pcm_silk, st->encoder_buffer, NULL, &zero, prefill, activity );
            /* Prevent a second switch in the real encode call. */
            st->silk_mode.oacCanSwitch = 0;
        }

        pcm_silk = pcm_buf + total_buffer*st->channels;
        ret = oaci_silk_Encode( silk_enc, &st->silk_mode, pcm_silk, frame_size, &enc, &nBytes, 0, activity );
        if (ret) {
            /*fprintf (stderr, "SILK encode error: %d\n", ret);*/
            /* Handle error */
            RESTORE_STACK;
            return OAC_INTERNAL_ERROR;
        }

        /* Extract SILK internal bandwidth for signaling in first byte */
        if (st->mode == MODE_SILK_ONLY) {
            if (st->silk_mode.internalSampleRate == 8000) {
                curr_bandwidth = OAC_BANDWIDTH_NARROWBAND;
            } else if (st->silk_mode.internalSampleRate == 12000) {
                curr_bandwidth = OAC_BANDWIDTH_MEDIUMBAND;
            } else if (st->silk_mode.internalSampleRate == 16000) {
                curr_bandwidth = OAC_BANDWIDTH_WIDEBAND;
            }
        } else {
            celt_assert( st->silk_mode.internalSampleRate == 16000 );
        }

        st->silk_mode.oacCanSwitch = st->silk_mode.switchReady && !st->nonfinal_frame;

        if (activity == VAD_NO_DECISION) {
            activity = (st->silk_mode.signalType != TYPE_NO_VOICE_ACTIVITY);
#ifdef ENABLE_DRED
            for (i = 0; i < frame_size*400/st->Fs; i++)
                st->activity_mem[i] = activity;
#endif
        }
        if (nBytes == 0) {
            unsigned char base_toc = oaci_gen_toc(st->mode, st->Fs/frame_size, curr_bandwidth);
            st->rangeFinal = 0;
            oaci_write_toc(base_toc, 1, 0, 0, st->format, st->stream_channels,
                           oaci_toc_samples_per_frame(base_toc, 400), data - toc_bytes);
            RESTORE_STACK;
            return toc_bytes;
        }

        /* FIXME: How do we allocate the redundancy for CBR? */
        if (st->silk_mode.oacCanSwitch) {
            if (st->application != OAC_APPLICATION_RESTRICTED_SILK) {
                redundancy_bytes = oaci_compute_redundancy_bytes(max_data_bytes, st->bitrate_bps, frame_rate,
                st->stream_channels);
                redundancy = (redundancy_bytes != 0);
            }
            celt_to_silk = 0;
            st->silk_bw_switch = 1;
        }
    }

    /* CELT processing */
    if (st->application != OAC_APPLICATION_RESTRICTED_SILK) {
        int endband = 21;

        switch (curr_bandwidth) {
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
        }
        celt_encoder_ctl(celt_enc, CELT_SET_END_BAND(endband));
        celt_encoder_ctl(celt_enc, CELT_SET_CHANNELS(st->stream_channels));
        celt_encoder_ctl(celt_enc, OAC_SET_BITRATE(OAC_BITRATE_MAX));
    }
    if (st->mode != MODE_SILK_ONLY) {
        oac_val32 celt_pred = 1;
        /* We may still decide to disable prediction later */
        if (st->silk_mode.reducedDependency || st->prev_olac)
            celt_pred = 0;
        /* No comb prefilter, so that we can always switch back to OLAC. */
        else if (st->application == OAC_APPLICATION_LOSSLESS)
            celt_pred = 1;
        celt_encoder_ctl(celt_enc, CELT_SET_PREDICTION(celt_pred));
    }

    ALLOC(tmp_prefill, st->channels*st->Fs/400, oac_res);
    if (st->mode != MODE_SILK_ONLY && st->mode != st->prev_mode && st->prev_mode > 0
        && st->application != OAC_APPLICATION_RESTRICTED_CELT) {
        OAC_COPY(tmp_prefill, &st->delay_buffer[(st->encoder_buffer - total_buffer - st->Fs/400)*st->channels],
        st->channels*st->Fs/400);
    }

    if (st->channels*(st->encoder_buffer - (frame_size + total_buffer)) > 0) {
        OAC_MOVE(st->delay_buffer, &st->delay_buffer[st->channels*frame_size],
        st->channels*(st->encoder_buffer - frame_size - total_buffer));
        OAC_COPY(&st->delay_buffer[st->channels*(st->encoder_buffer - frame_size - total_buffer)],
             &pcm_buf[0],
            (frame_size + total_buffer)*st->channels);
    } else {
        OAC_COPY(st->delay_buffer, &pcm_buf[(frame_size + total_buffer - st->encoder_buffer)*st->channels],
        st->encoder_buffer*st->channels);
    }
    /* oaci_gain_fade() and oaci_stereo_fade() need to be after the buffer copying
       because we don't want any of this to affect the SILK part */
    if ((st->prev_HB_gain < Q15ONE || HB_gain < Q15ONE) && celt_mode != NULL) {
        oaci_gain_fade(pcm_buf, pcm_buf,
             st->prev_HB_gain, HB_gain, celt_mode->overlap, frame_size, st->channels, celt_mode->window, st->Fs);
    }
    st->prev_HB_gain = HB_gain;
    if (st->mode != MODE_HYBRID || st->stream_channels == 1) {
        /* Never narrow the stereo image of a lossless frame, whatever the
           equivalent rate of a small buffer or of the fallback's bit-rate. */
        if (st->application == OAC_APPLICATION_LOSSLESS || equiv_rate > 32000)
            st->silk_mode.stereoWidth_Q14 = 16384;
        else if (equiv_rate < 16000)
            st->silk_mode.stereoWidth_Q14 = 0;
        else
            st->silk_mode.stereoWidth_Q14 = 16384 - 2048*(oac_int32)(32000 - equiv_rate)/(equiv_rate - 14000);
    }
    if (!st->energy_masking && st->channels == 2) {
        /* Apply stereo width reduction (at low bitrates) */
        if (st->hybrid_stereo_width_Q14 < (1<<14) || st->silk_mode.stereoWidth_Q14 < (1<<14)) {
            oac_val16 g1, g2;
            g1 = st->hybrid_stereo_width_Q14;
            g2 = (oac_val16)(st->silk_mode.stereoWidth_Q14);
#ifdef FIXED_POINT
            g1 = g1 == 16384 ? Q15ONE : SHL16(g1, 1);
            g2 = g2 == 16384 ? Q15ONE : SHL16(g2, 1);
#else
            g1 *= (1.f/16384);
            g2 *= (1.f/16384);
#endif
            if (celt_mode != NULL) {
                oaci_stereo_fade(pcm_buf, pcm_buf, g1, g2, celt_mode->overlap,
                     frame_size, st->channels, celt_mode->window, st->Fs);
            }
            st->hybrid_stereo_width_Q14 = st->silk_mode.stereoWidth_Q14;
        }
    }

    if (st->mode != MODE_CELT_ONLY && oaci_ec_tell(&enc) + 17 + 20*(st->mode == MODE_HYBRID) <= 8*(max_data_bytes - toc_bytes)) {
        /* For SILK mode, the redundancy is inferred from the length */
        if (st->mode == MODE_HYBRID)
            oaci_ec_enc_bit_logp(&enc, redundancy, 12);
        if (redundancy) {
            int max_redundancy;
            oaci_ec_enc_bit_logp(&enc, celt_to_silk, 1);
            if (st->mode == MODE_HYBRID) {
                /* Reserve the 8 bits needed for the redundancy length,
                   and at least a few bits for CELT if possible */
                max_redundancy = (max_data_bytes - toc_bytes) - ((oaci_ec_tell(&enc) + 8 + 3 + 7)>>3);
            } else
                max_redundancy = (max_data_bytes - toc_bytes) - ((oaci_ec_tell(&enc) + 7)>>3);
            /* Target the same bit-rate for redundancy as for the rest,
               up to a max of 257 bytes */
            redundancy_bytes = IMIN(max_redundancy, redundancy_bytes);
            redundancy_bytes = IMIN(257, IMAX(2, redundancy_bytes));
            if (st->mode == MODE_HYBRID)
                oaci_ec_enc_uint(&enc, redundancy_bytes - 2, 256);
        }
    } else {
        redundancy = 0;
    }

    if (!redundancy) {
        st->silk_bw_switch = 0;
        redundancy_bytes = 0;
    }
    if (st->mode != MODE_CELT_ONLY)start_band = 17;

    if (st->mode == MODE_SILK_ONLY) {
        ret = (oaci_ec_tell(&enc) + 7)>>3;
        oaci_ec_enc_done(&enc);
        nb_compr_bytes = ret;
    } else {
        nb_compr_bytes = (max_data_bytes - toc_bytes) - redundancy_bytes;
#ifdef ENABLE_DRED
        if (st->dred_duration > 0) {
            int max_celt_bytes;
            oac_int32 dred_bytes = oaci_bitrate_to_bits(dred_bitrate_bps, st->Fs, frame_size)/8;
            /* Allow CELT to steal up to 25% of the remaining bits. */
            max_celt_bytes = nb_compr_bytes - dred_bytes*3/4;
            /* But try to give CELT at least 5 bytes to prevent a mismatch with
               the redundancy signaling. */
            max_celt_bytes = IMAX((oaci_ec_tell(&enc) + 7)/8 + 5, max_celt_bytes);
            /* Subject to the original max. */
            nb_compr_bytes = IMIN(nb_compr_bytes, max_celt_bytes);
        }
#endif
        oaci_ec_enc_shrink(&enc, nb_compr_bytes);
    }

#ifndef DISABLE_FLOAT_API
    if (redundancy || st->mode != MODE_SILK_ONLY)
        celt_encoder_ctl(celt_enc, CELT_SET_ANALYSIS(analysis_info));
#endif
    if (st->mode == MODE_HYBRID) {
        SILKInfo info;
        info.signalType = st->silk_mode.signalType;
        info.offset = st->silk_mode.offset;
        celt_encoder_ctl(celt_enc, CELT_SET_SILK_INFO(&info));
    }

    /* 5 ms redundant frame for CELT->SILK */
    if (redundancy && celt_to_silk) {
        int err;
        celt_encoder_ctl(celt_enc, CELT_SET_START_BAND(0));
        celt_encoder_ctl(celt_enc, OAC_SET_VBR(0));
        celt_encoder_ctl(celt_enc, OAC_SET_BITRATE(OAC_BITRATE_MAX));
        err = oaci_celt_encode_with_ec(celt_enc, pcm_buf, st->Fs/200, data + nb_compr_bytes, redundancy_bytes, NULL);
        if (err < 0) {
            RESTORE_STACK;
            return OAC_INTERNAL_ERROR;
        }
        celt_encoder_ctl(celt_enc, OAC_GET_FINAL_RANGE(&redundant_rng));
        celt_encoder_ctl(celt_enc, OAC_RESET_STATE);
    }

    if (st->application != OAC_APPLICATION_RESTRICTED_SILK)
        celt_encoder_ctl(celt_enc, CELT_SET_START_BAND(start_band));

    if (st->mode != MODE_SILK_ONLY) {
        celt_encoder_ctl(celt_enc, OAC_SET_VBR(st->use_vbr));
        if (st->mode == MODE_HYBRID) {
            if (st->use_vbr) {
                /* Never go below the minimum rate CELT accepts (the ctl would fail). */
                celt_encoder_ctl(celt_enc, OAC_SET_BITRATE(IMAX(501, st->bitrate_bps - st->silk_mode.bitRate)));
                celt_encoder_ctl(celt_enc, OAC_SET_VBR_CONSTRAINT(0));
            }
        } else {
            if (st->use_vbr) {
                celt_encoder_ctl(celt_enc, OAC_SET_VBR(1));
                celt_encoder_ctl(celt_enc, OAC_SET_VBR_CONSTRAINT(st->vbr_constraint));
                celt_encoder_ctl(celt_enc, OAC_SET_BITRATE(st->bitrate_bps));
            }
        }
#ifdef ENABLE_DRED
        /* When Using DRED CBR, we can actually make the CELT part VBR and have DRED pick up the slack. */
        if (!st->use_vbr && st->dred_duration > 0) {
            oac_int32 celt_bitrate = st->bitrate_bps;
            celt_encoder_ctl(celt_enc, OAC_SET_VBR(1));
            celt_encoder_ctl(celt_enc, OAC_SET_VBR_CONSTRAINT(0));
            if (st->mode == MODE_HYBRID) {
                celt_bitrate = IMAX(501, celt_bitrate - st->silk_mode.bitRate);
            }
            celt_encoder_ctl(celt_enc, OAC_SET_BITRATE(celt_bitrate));
        }
#endif
        if (st->mode != st->prev_mode && st->prev_mode > 0 && st->application != OAC_APPLICATION_RESTRICTED_CELT) {
            unsigned char dummy[2];
            celt_encoder_ctl(celt_enc, OAC_RESET_STATE);

            /* Prefilling */
            oaci_celt_encode_with_ec(celt_enc, tmp_prefill, st->Fs/400, dummy, 2, NULL);
            celt_encoder_ctl(celt_enc, CELT_SET_PREDICTION(0));
        }
        /* Code the frame losslessly in place of CELT when that is what the
           application asked for, or when it is cheaper than the lossy target. */
        if (olac_allowed && st->mode == MODE_CELT_ONLY && !redundancy
            && (st->application == OAC_APPLICATION_LOSSLESS
                || oaci_try_olac(st, celt_enc, curr_bandwidth, activity, is_silence))) {
            int olac_max_bytes = max_data_bytes - toc_bytes;
            /* In the lossy applications the frame also has to fit the bit-rate
               (the output buffer already does in CBR). */
            if (st->application != OAC_APPLICATION_LOSSLESS)
                olac_max_bytes = IMIN(olac_max_bytes, (oaci_bitrate_to_bits(st->bitrate_bps, st->Fs, frame_size) + 4)/8 - toc_bytes);
            ret = oaci_olac_encode_frame(st, celt_enc, pcm_buf, frame_size, lsb_depth, data, olac_max_bytes);
            olac = ret > 0;
            if (!olac && st->application == OAC_APPLICATION_LOSSLESS && !st->lossy_fallback) {
                RESTORE_STACK;
                return OAC_BUFFER_TOO_SMALL;
            }
        }
        /* If false, we already busted the budget and we'll end up with a "PLC frame" */
        if (!olac && oaci_ec_tell(&enc) <= 8*nb_compr_bytes) {
            ret = oaci_celt_encode_with_ec(celt_enc, pcm_buf, frame_size, NULL, nb_compr_bytes, &enc);
            if (ret < 0) {
                RESTORE_STACK;
                return OAC_INTERNAL_ERROR;
            }
            /* Put CELT->SILK redundancy data in the right place. */
            if (redundancy && celt_to_silk && st->mode == MODE_HYBRID && nb_compr_bytes != ret) {
                OAC_MOVE(data + ret, data + nb_compr_bytes, redundancy_bytes);
                nb_compr_bytes = ret + redundancy_bytes;
            }
        }
        if (!olac)
            celt_encoder_ctl(celt_enc, OAC_GET_FINAL_RANGE(&st->rangeFinal));
    } else {
        st->rangeFinal = enc.rng;
    }

    /* 5 ms redundant frame for SILK->CELT */
    if (redundancy && !celt_to_silk) {
        int err;
        unsigned char dummy[2];
        int N2, N4;
        N2 = st->Fs/200;
        N4 = st->Fs/400;

        celt_encoder_ctl(celt_enc, OAC_RESET_STATE);
        celt_encoder_ctl(celt_enc, CELT_SET_START_BAND(0));
        celt_encoder_ctl(celt_enc, CELT_SET_PREDICTION(0));
        celt_encoder_ctl(celt_enc, OAC_SET_VBR(0));
        celt_encoder_ctl(celt_enc, OAC_SET_BITRATE(OAC_BITRATE_MAX));

        if (st->mode == MODE_HYBRID) {
            /* Shrink packet to what the encoder actually used. */
            nb_compr_bytes = ret;
            oaci_ec_enc_shrink(&enc, nb_compr_bytes);
        }
        /* NOTE: We could speed this up slightly (at the expense of code size) by just adding a function that prefills the buffer */
        oaci_celt_encode_with_ec(celt_enc, pcm_buf + st->channels*(frame_size - N2 - N4), N4, dummy, 2, NULL);

        err = oaci_celt_encode_with_ec(celt_enc, pcm_buf + st->channels*(frame_size - N2), N2, data + nb_compr_bytes,
        redundancy_bytes, NULL);
        if (err < 0) {
            RESTORE_STACK;
            return OAC_INTERNAL_ERROR;
        }
        celt_encoder_ctl(celt_enc, OAC_GET_FINAL_RANGE(&redundant_rng));
    }



    /* Signalling the mode and the framing in the first one to three bytes */
    data -= toc_bytes;
    {
        unsigned char base_toc = oaci_gen_toc(olac ? MODE_OLAC : st->mode, st->Fs/frame_size, curr_bandwidth);
        oaci_write_toc(base_toc, 1, 0, 0, st->format, st->stream_channels,
                       oaci_toc_samples_per_frame(base_toc, 400), data);
    }

    st->rangeFinal ^= redundant_rng;

    if (to_celt)
        st->prev_mode = MODE_CELT_ONLY;
    else
        st->prev_mode = st->mode;
    st->prev_olac = olac;
    if (st->channels <= MAX_CHANNELS) {
        /* What CELT will look back on if it takes over from OLAC at the next
           frame (see olac_lookback). */
        int n = IMIN(2*HALF_OVERLAP + 1, frame_size);
        OAC_MOVE(st->olac_lookback, st->olac_lookback + n*st->channels, (2*HALF_OVERLAP + 1 - n)*st->channels);
        OAC_COPY(st->olac_lookback + (2*HALF_OVERLAP + 1 - n)*st->channels, pcm_buf + (frame_size - n)*st->channels,
                 n*st->channels);
    }
    st->prev_channels = st->stream_channels;
    st->prev_framesize = frame_size;

    st->first = 0;

    /* DTX decision (never for lossless, since a DTX frame is not lossless) */
    if (st->use_dtx && !st->silk_mode.useDTX && st->application != OAC_APPLICATION_LOSSLESS) {
        if (oaci_decide_dtx_mode(activity, &st->nb_no_activity_ms_Q1, 2*1000*frame_size/st->Fs)) {
            st->rangeFinal = 0;
            RESTORE_STACK;
            return toc_bytes;
        }
    } else {
        st->nb_no_activity_ms_Q1 = 0;
    }

    /* In the unlikely case that the SILK encoder busted its target, tell
       the decoder to call the PLC */
    if (oaci_ec_tell(&enc) > (max_data_bytes - toc_bytes)*8) {
        if (max_data_bytes < toc_bytes + 1) {
            RESTORE_STACK;
            return OAC_BUFFER_TOO_SMALL;
        }
        data[toc_bytes] = 0;
        ret = 1;
        st->rangeFinal = 0;
    } else if (st->mode == MODE_SILK_ONLY && !redundancy) {
        /*When in LPC only mode it's perfectly
           reasonable to strip off trailing zero bytes as
           the required range decoder behavior is to
           fill these in. This can't be done when the MDCT
           modes are used because the decoder needs to know
           the actual length for allocation purposes.*/
        while (ret > 2 && data[toc_bytes + ret - 1] == 0) ret--;
    }
    /* Count ToC and redundancy */
    ret += toc_bytes + redundancy_bytes;
    apply_padding = !st->use_vbr;
#ifdef ENABLE_DRED
    if (st->dred_duration > 0 && st->dred_encoder.loaded && first_frame) {
        oac_extension_data extension;
        unsigned char buf[DRED_MAX_DATA_SIZE];
        int dred_chunks;
        int dred_bytes_left;
        dred_chunks = IMIN((st->dred_duration + 5)/4, DRED_NUM_REDUNDANCY_FRAMES/2);
        if (st->use_vbr) dred_chunks = IMIN(dred_chunks, st->dred_target_chunks);
        /* Remaining space for DRED, accounting for the 2 extra bytes for the
           padding length and the extension number. Padding no longer costs a
           frame-count byte: it is the P bit of the ToC we already counted. */
        dred_bytes_left = IMIN(DRED_MAX_DATA_SIZE, orig_max_data_bytes - ret - 2);
        /* Account for the extra bytes required to signal large padding length. */
        dred_bytes_left -= (dred_bytes_left + 1 + DRED_EXPERIMENTAL_BYTES)/255;
        /* Check whether we actually have something to encode. */
        if (dred_chunks >= 1 && dred_bytes_left >= DRED_MIN_BYTES + DRED_EXPERIMENTAL_BYTES) {
            int dred_bytes;
# ifdef DRED_EXPERIMENTAL_VERSION
            /* Add temporary extension type and version.
               These bytes will be removed once extension is finalized. */
            buf[0] = 'D';
            buf[1] = DRED_EXPERIMENTAL_VERSION;
# endif
            dred_bytes = oaci_dred_encode_silk_frame(&st->dred_encoder, buf + DRED_EXPERIMENTAL_BYTES, dred_chunks,
            dred_bytes_left - DRED_EXPERIMENTAL_BYTES,
                                               st->dred_q0, st->dred_dQ, st->dred_qmax, st->activity_mem, st->arch);
            if (dred_bytes > 0) {
                dred_bytes += DRED_EXPERIMENTAL_BYTES;
                celt_assert(dred_bytes <= dred_bytes_left);
                extension.id = DRED_EXTENSION_ID;
                extension.frame = 0;
                extension.data = buf;
                extension.len = dred_bytes;
                ret = oac_packet_pad_impl(data, ret, orig_max_data_bytes, !st->use_vbr, &extension, 1);
                if (ret < 0) {
                    RESTORE_STACK;
                    return OAC_INTERNAL_ERROR;
                }
                apply_padding = 0;
            }
        }
    }
#else
    (void)first_frame; /* Avoids a warning about first_frame being unused. */
#endif
    if (apply_padding) {
        if (oac_packet_pad(data, ret, orig_max_data_bytes) != OAC_OK) {
            RESTORE_STACK;
            return OAC_INTERNAL_ERROR;
        }
        ret = orig_max_data_bytes;
    }
    RESTORE_STACK;
    return ret;
}



oac_int32 oac_encode(OacEncoder *st, const oac_int16 *pcm, int analysis_frame_size,
                     unsigned char *data, oac_int32 max_data_bytes) {
    int i, ret;
    int frame_size;
    VARDECL(oac_res, in);
    ALLOC_STACK;

    frame_size = oaci_frame_size_select(st->application, analysis_frame_size, st->variable_duration, st->Fs);
    if (frame_size <= 0) {
        RESTORE_STACK;
        return OAC_BAD_ARG;
    }
    ALLOC(in, frame_size*st->channels, oac_res);

    for (i = 0; i < frame_size*st->channels; i++)
        in[i] = INT16TORES(pcm[i]);
    ret = oac_encode_native(st, in, frame_size, data, max_data_bytes, 16,
                            pcm, analysis_frame_size, 0, -2, st->channels, oaci_downmix_int, 1);
    RESTORE_STACK;
    return ret;
}

#if defined(FIXED_POINT)
oac_int32 oac_encode24(OacEncoder *st, const oac_int32 *pcm, int analysis_frame_size,
                       unsigned char *data, oac_int32 max_data_bytes) {
    int frame_size;
    frame_size = oaci_frame_size_select(st->application, analysis_frame_size, st->variable_duration, st->Fs);
    return oac_encode_native(st, pcm, frame_size, data, max_data_bytes, MAX_ENCODING_DEPTH,
                             pcm, analysis_frame_size, 0, -2, st->channels, oaci_downmix_int24, 0);
}
#else
oac_int32 oac_encode24(OacEncoder *st, const oac_int32 *pcm, int analysis_frame_size,
                       unsigned char *data, oac_int32 max_data_bytes) {
    int i, ret;
    int frame_size;
    VARDECL(oac_res, in);
    ALLOC_STACK;

    frame_size = oaci_frame_size_select(st->application, analysis_frame_size, st->variable_duration, st->Fs);
    if (frame_size <= 0) {
        RESTORE_STACK;
        return OAC_BAD_ARG;
    }
    ALLOC(in, frame_size*st->channels, oac_res);

    for (i = 0; i < frame_size*st->channels; i++)
        in[i] = INT24TORES(pcm[i]);
    ret = oac_encode_native(st, in, frame_size, data, max_data_bytes, MAX_ENCODING_DEPTH,
                            pcm, analysis_frame_size, 0, -2, st->channels, oaci_downmix_int24, 1);
    RESTORE_STACK;
    return ret;
}
#endif


#ifndef DISABLE_FLOAT_API

# if !defined(FIXED_POINT)
oac_int32 oac_encode_float(OacEncoder *st, const float *pcm, int analysis_frame_size,
                           unsigned char *data, oac_int32 out_data_bytes) {
    int frame_size;
    frame_size = oaci_frame_size_select(st->application, analysis_frame_size, st->variable_duration, st->Fs);
    return oac_encode_native(st, pcm, frame_size, data, out_data_bytes, MAX_ENCODING_DEPTH,
                             pcm, analysis_frame_size, 0, -2, st->channels, oaci_downmix_float, 1);
}
# else
oac_int32 oac_encode_float(OacEncoder *st, const float *pcm, int analysis_frame_size,
                           unsigned char *data, oac_int32 max_data_bytes) {
    int i, ret;
    int frame_size;
    VARDECL(oac_res, in);
    ALLOC_STACK;

    frame_size = oaci_frame_size_select(st->application, analysis_frame_size, st->variable_duration, st->Fs);
    if (frame_size <= 0) {
        RESTORE_STACK;
        return OAC_BAD_ARG;
    }
    ALLOC(in, frame_size*st->channels, oac_res);

    for (i = 0; i < frame_size*st->channels; i++)
        in[i] = FLOAT2RES(pcm[i]);
    ret = oac_encode_native(st, in, frame_size, data, max_data_bytes, MAX_ENCODING_DEPTH,
                            pcm, analysis_frame_size, 0, -2, st->channels, oaci_downmix_float, 1);
    RESTORE_STACK;
    return ret;
}
# endif

#endif


int oac_encoder_ctl(OacEncoder *st, int request, ...) {
    int ret;
    CELTEncoder *celt_enc = NULL;
    va_list ap;

    ret = OAC_OK;
    va_start(ap, request);

    if (st->application != OAC_APPLICATION_RESTRICTED_SILK)
        celt_enc = (CELTEncoder*)((char*)st + st->celt_enc_offset);

    switch (request) {
        case OAC_SET_APPLICATION_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (st->application == OAC_APPLICATION_RESTRICTED_SILK
                || st->application == OAC_APPLICATION_RESTRICTED_CELT) {
                ret = OAC_BAD_ARG;
                break;
            }
            if ((value != OAC_APPLICATION_VOIP && value != OAC_APPLICATION_AUDIO
                 && value != OAC_APPLICATION_RESTRICTED_LOWDELAY && value != OAC_APPLICATION_LOSSLESS)
                || (value == OAC_APPLICATION_LOSSLESS && !oaci_lossless_supported(st->Fs, st->channels, st->format))
                || (!st->first && st->application != value)) {
                ret = OAC_BAD_ARG;
                break;
            }
            st->application = value;
#ifndef DISABLE_FLOAT_API
            st->analysis.application = value;
#endif
        }
        break;
        case OAC_GET_APPLICATION_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->application;
        }
        break;
        case OAC_SET_BITRATE_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value != OAC_AUTO && value != OAC_BITRATE_MAX) {
                if (value <= 0)
                    goto bad_arg;
                else if (value <= 500)
                    value = 500;
                else if (value > (oac_int32)CELT_MAX_BITRATE_PER_CHANNEL*st->channels)
                    value = (oac_int32)CELT_MAX_BITRATE_PER_CHANNEL*st->channels;
            }
            st->user_bitrate_bps = value;
        }
        break;
        case OAC_GET_BITRATE_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = oaci_user_bitrate_to_bitrate(st, st->prev_framesize, OAC_SIZE_MAX + 1);
        }
        break;
        case OAC_SET_FORCE_CHANNELS_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if ((value < 1 || value > st->channels) && value != OAC_AUTO) {
                goto bad_arg;
            }
            st->force_channels = value;
        }
        break;
        case OAC_GET_FORCE_CHANNELS_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->force_channels;
        }
        break;
        case OAC_SET_MAX_BANDWIDTH_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value < OAC_BANDWIDTH_NARROWBAND || value > OAC_BANDWIDTH_FULLBAND) {
                goto bad_arg;
            }
            st->max_bandwidth = value;
            if (st->max_bandwidth == OAC_BANDWIDTH_NARROWBAND) {
                st->silk_mode.maxInternalSampleRate = 8000;
            } else if (st->max_bandwidth == OAC_BANDWIDTH_MEDIUMBAND) {
                st->silk_mode.maxInternalSampleRate = 12000;
            } else {
                st->silk_mode.maxInternalSampleRate = 16000;
            }
        }
        break;
        case OAC_GET_MAX_BANDWIDTH_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->max_bandwidth;
        }
        break;
        case OAC_SET_BANDWIDTH_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if ((value < OAC_BANDWIDTH_NARROWBAND || value > OAC_BANDWIDTH_FULLBAND) && value != OAC_AUTO) {
                goto bad_arg;
            }
            st->user_bandwidth = value;
            if (st->user_bandwidth == OAC_BANDWIDTH_NARROWBAND) {
                st->silk_mode.maxInternalSampleRate = 8000;
            } else if (st->user_bandwidth == OAC_BANDWIDTH_MEDIUMBAND) {
                st->silk_mode.maxInternalSampleRate = 12000;
            } else {
                st->silk_mode.maxInternalSampleRate = 16000;
            }
        }
        break;
        case OAC_GET_BANDWIDTH_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->bandwidth;
        }
        break;
        case OAC_SET_DTX_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value < 0 || value > 1) {
                goto bad_arg;
            }
            st->use_dtx = value;
        }
        break;
        case OAC_GET_DTX_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->use_dtx;
        }
        break;
        case OAC_SET_COMPLEXITY_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value < 0 || value > 10) {
                goto bad_arg;
            }
            st->silk_mode.complexity = value;
            if (st->application != OAC_APPLICATION_RESTRICTED_SILK)
                celt_encoder_ctl(celt_enc, OAC_SET_COMPLEXITY(value));
        }
        break;
        case OAC_GET_COMPLEXITY_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->silk_mode.complexity;
        }
        break;
        case OAC_SET_INBAND_FEC_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value < 0 || value > 2) {
                goto bad_arg;
            }
            st->fec_config = value;
            st->silk_mode.useInBandFEC = (value != 0);
        }
        break;
        case OAC_GET_INBAND_FEC_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->fec_config;
        }
        break;
        case OAC_SET_PACKET_LOSS_PERC_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value < 0 || value > 100) {
                goto bad_arg;
            }
            st->silk_mode.packetLossPercentage = value;
            if (st->application != OAC_APPLICATION_RESTRICTED_SILK)
                celt_encoder_ctl(celt_enc, OAC_SET_PACKET_LOSS_PERC(value));
        }
        break;
        case OAC_GET_PACKET_LOSS_PERC_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->silk_mode.packetLossPercentage;
        }
        break;
        case OAC_SET_VBR_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value < 0 || value > 1) {
                goto bad_arg;
            }
            st->use_vbr = value;
            st->silk_mode.useCBR = 1 - value;
        }
        break;
        case OAC_GET_VBR_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->use_vbr;
        }
        break;
        case OAC_SET_VOICE_RATIO_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value < -1 || value > 100) {
                goto bad_arg;
            }
            st->voice_ratio = value;
        }
        break;
        case OAC_GET_VOICE_RATIO_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->voice_ratio;
        }
        break;
        case OAC_SET_VBR_CONSTRAINT_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value < 0 || value > 1) {
                goto bad_arg;
            }
            st->vbr_constraint = value;
        }
        break;
        case OAC_GET_VBR_CONSTRAINT_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->vbr_constraint;
        }
        break;
        case OAC_SET_SIGNAL_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value != OAC_AUTO && value != OAC_SIGNAL_VOICE && value != OAC_SIGNAL_MUSIC) {
                goto bad_arg;
            }
            st->signal_type = value;
        }
        break;
        case OAC_GET_SIGNAL_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->signal_type;
        }
        break;
        case OAC_GET_LOOKAHEAD_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->Fs/400;
            if (st->application != OAC_APPLICATION_RESTRICTED_LOWDELAY
                && st->application != OAC_APPLICATION_RESTRICTED_CELT
                && st->application != OAC_APPLICATION_LOSSLESS)
                *value += st->delay_compensation;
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
        case OAC_GET_FINAL_RANGE_REQUEST:
        {
            oac_uint32 *value = va_arg(ap, oac_uint32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->rangeFinal;
        }
        break;
        case OAC_SET_LSB_DEPTH_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value < 8 || value > 24) {
                goto bad_arg;
            }
            st->lsb_depth = value;
        }
        break;
        case OAC_GET_LSB_DEPTH_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->lsb_depth;
        }
        break;
        case OAC_SET_EXPERT_FRAME_DURATION_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value != OAC_FRAMESIZE_ARG    && value != OAC_FRAMESIZE_2_5_MS
                && value != OAC_FRAMESIZE_5_MS   && value != OAC_FRAMESIZE_10_MS
                && value != OAC_FRAMESIZE_20_MS  && value != OAC_FRAMESIZE_40_MS
                && value != OAC_FRAMESIZE_60_MS  && value != OAC_FRAMESIZE_80_MS
                && value != OAC_FRAMESIZE_120_MS) {
                goto bad_arg;
            }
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
        case OAC_SET_PREDICTION_DISABLED_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value > 1 || value < 0)
                goto bad_arg;
            st->silk_mode.reducedDependency = value;
        }
        break;
        case OAC_GET_PREDICTION_DISABLED_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value)
                goto bad_arg;
            *value = st->silk_mode.reducedDependency;
        }
        break;
        case OAC_SET_LOSSY_FALLBACK_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value < 0 || value > 1) {
                goto bad_arg;
            }
            st->lossy_fallback = value;
        }
        break;
        case OAC_GET_LOSSY_FALLBACK_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value)
                goto bad_arg;
            *value = st->lossy_fallback;
        }
        break;
        case OAC_SET_PHASE_INVERSION_DISABLED_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value < 0 || value > 1) {
                goto bad_arg;
            }
            if (st->application != OAC_APPLICATION_RESTRICTED_SILK)
                celt_encoder_ctl(celt_enc, OAC_SET_PHASE_INVERSION_DISABLED(value));
        }
        break;
        case OAC_GET_PHASE_INVERSION_DISABLED_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            if (st->application != OAC_APPLICATION_RESTRICTED_SILK)
                celt_encoder_ctl(celt_enc, OAC_GET_PHASE_INVERSION_DISABLED(value));
            else
                *value = 0;
        }
        break;
#ifdef ENABLE_DRED
        case OAC_SET_DRED_DURATION_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if (value < 0 || value > DRED_MAX_FRAMES) {
                goto bad_arg;
            }
            st->dred_duration = value;
            st->silk_mode.useDRED = !!value;
        }
        break;
        case OAC_GET_DRED_DURATION_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            *value = st->dred_duration;
        }
        break;
#endif
        case OAC_RESET_STATE:
        {
            void *silk_enc;
            silk_EncControlStruct dummy;
            char *start;
            silk_enc = (char*)st + st->silk_enc_offset;
#ifndef DISABLE_FLOAT_API
            oaci_tonality_analysis_reset(&st->analysis);
#endif

            start = (char*)&st->OAC_ENCODER_RESET_START;
            OAC_CLEAR(start, st->silk_enc_offset - (start - (char*)st));

            if (st->application != OAC_APPLICATION_RESTRICTED_SILK)
                celt_encoder_ctl(celt_enc, OAC_RESET_STATE);
            /* silkEncSizeBytes is zero whenever oac_encoder_init() skipped the
               SILK encoder -- ambisonics, or OAC_APPLICATION_RESTRICTED_CELT --
               and then silk_enc aliases the CELT encoder, so re-initialising it
               here would write SILK state straight over CELT's. Comparing the
               two offsets tests exactly that, and keeps working whatever the
               skip condition in oac_encoder_init() grows into. The channel
               count is clamped the same way oac_encoder_init() clamps it. */
            if (st->celt_enc_offset != st->silk_enc_offset)
                oaci_silk_InitEncoder( silk_enc, IMIN(st->channels, 2), st->arch, &dummy );
#ifdef ENABLE_DRED
            /* Initialize DRED Encoder */
            oaci_dred_encoder_reset( &st->dred_encoder );
#endif
            st->stream_channels = st->channels;
            st->hybrid_stereo_width_Q14 = 1<<14;
            st->prev_HB_gain = Q15ONE;
            st->first = 1;
            st->mode = MODE_HYBRID;
            st->bandwidth = OAC_BANDWIDTH_FULLBAND;
            st->variable_HP_smth2_Q15 = silk_LSHIFT( oaci_silk_lin2log( VARIABLE_HP_MIN_CUTOFF_HZ ), 8 );
        }
        break;
        case OAC_SET_FORCE_MODE_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            if ((value < MODE_SILK_ONLY || value > MODE_CELT_ONLY) && value != OAC_AUTO) {
                goto bad_arg;
            }
            st->user_forced_mode = value;
        }
        break;
        case OAC_SET_LFE_REQUEST:
        {
            oac_int32 value = va_arg(ap, oac_int32);
            st->lfe = value;
            if (st->application != OAC_APPLICATION_RESTRICTED_SILK)
                ret = celt_encoder_ctl(celt_enc, OAC_SET_LFE(value));
        }
        break;
        case OAC_SET_ENERGY_MASK_REQUEST:
        {
            celt_glog *value = va_arg(ap, celt_glog*);
            st->energy_masking = value;
            if (st->application != OAC_APPLICATION_RESTRICTED_SILK)
                ret = celt_encoder_ctl(celt_enc, OAC_SET_ENERGY_MASK(value));
        }
        break;
        case OAC_GET_IN_DTX_REQUEST:
        {
            oac_int32 *value = va_arg(ap, oac_int32*);
            if (!value) {
                goto bad_arg;
            }
            if (st->silk_mode.useDTX && (st->prev_mode == MODE_SILK_ONLY || st->prev_mode == MODE_HYBRID)) {
                /* DTX determined by Silk. */
                silk_encoder *silk_enc = (silk_encoder*)(void *)((char*)st + st->silk_enc_offset);
                *value = silk_enc->state_Fxx[0].sCmn.noSpeechCounter >= NB_SPEECH_FRAMES_BEFORE_DTX;
                /* Stereo: check second channel unless only the middle channel was encoded. */
                if (*value == 1 && st->silk_mode.nChannelsInternal == 2 && silk_enc->prev_decode_only_middle == 0) {
                    *value = silk_enc->state_Fxx[1].sCmn.noSpeechCounter >= NB_SPEECH_FRAMES_BEFORE_DTX;
                }
            } else if (st->use_dtx) {
                /* DTX determined by Oac. */
                *value = st->nb_no_activity_ms_Q1 >= NB_SPEECH_FRAMES_BEFORE_DTX*20*2;
            } else {
                *value = 0;
            }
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
# ifdef ENABLE_DRED
            ret = oaci_dred_encoder_load_model(&st->dred_encoder, data, len);
# endif
        }
        break;
#endif
        case CELT_GET_MODE_REQUEST:
        {
            const CELTMode ** value = va_arg(ap, const CELTMode**);
            if (!value) {
                goto bad_arg;
            }
            celt_assert(celt_enc != NULL);
            ret = celt_encoder_ctl(celt_enc, CELT_GET_MODE(value));
        }
        break;
        default:
            /* fprintf(stderr, "unknown oac_encoder_ctl() request: %d", request);*/
            ret = OAC_UNIMPLEMENTED;
            break;
    }
    va_end(ap);
    return ret;
bad_arg:
    va_end(ap);
    return OAC_BAD_ARG;
}

void oac_encoder_destroy(OacEncoder *st) {
    oac_free(st);
}
