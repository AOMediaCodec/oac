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

/* Copyright (c) 2007-2008 CSIRO
   Copyright (c) 2007-2009 Xiph.Org Foundation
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

#include "quant_bands.h"
#include "laplace.h"
#include <math.h>
#include "os_support.h"
#include "arch.h"
#include "mathops.h"
#include "float_cast.h"
#include "rate.h"

/* Mean energy in each band quantized in Q4 */
const signed char oaci_eMeans[25] = {
    103, 100, 92, 85, 81,
    77, 72, 70, 78, 75,
    73, 71, 78, 74, 69,
    72, 70, 74, 76, 71,
    60, 60, 60, 60, 60
};

#define BETA_INTRA 4915
#define COARSE_PRED_STEP (((oac_int64)(32768 - BETA_INTRA))<<(DB_SHIFT - 15))

/*Parameters of the Laplace-like probability models used for the coarse energy.
   There is one pair of parameters for each frame size and band number.
   The first number of each pair is the probability of 0, and the second is the
   decay rate, both in Q8 precision.*/
static const unsigned char e_prob_model[4][42] = {
    /*120 sample frames.*/
    {
        24, 179,  48, 138,  54, 135,  54, 132,  53, 134,  56, 133,  55, 132,
        55, 132,  61, 114,  70,  96,  74,  88,  75,  88,  87,  74,  89,  66,
        91,  67, 100,  59, 108,  50, 120,  40, 122,  37,  97,  43,  78,  50
    },
    /*240 sample frames.*/
    {
        23, 178,  54, 115,  63, 102,  66,  98,  69,  99,  74,  89,  71,  91,
        73,  91,  78,  89,  86,  80,  92,  66,  93,  64, 102,  59, 103,  60,
        104,  60, 117,  52, 123,  44, 138,  35, 133,  31,  97,  38,  77,  45
    },
    /*480 sample frames.*/
    {
        21, 178,  59, 110,  71,  86,  75,  85,  84,  83,  91,  66,  88,  73,
        87,  72,  92,  75,  98,  72, 105,  58, 107,  54, 115,  52, 114,  55,
        112,  56, 129,  51, 132,  40, 150,  33, 140,  29,  98,  35,  77,  42
    },
    /*960 sample frames.*/
    {
        22, 178,  63, 114,  74,  82,  84,  83,  92,  82, 103,  62,  96,  72,
        96,  67, 101,  73, 107,  72, 113,  55, 118,  52, 125,  52, 118,  52,
        117,  55, 135,  49, 137,  39, 157,  32, 145,  29,  97,  33,  77,  40
    }
};

static const unsigned char small_energy_icdf[3] = {2, 1, 0};

/* Bit-exact coarse energy reconstruction step shared by encoder and decoder. */
static OAC_INLINE celt_glog oaci_coarse_energy_step(oac_int64 *prev, int qi) {
    oac_int64 tmp;
    tmp = *prev + (oac_int64)qi*((oac_int64)1<<DB_SHIFT);
    *prev += (oac_int64)qi*COARSE_PRED_STEP;
    if (tmp > GCONST(28.f))
        tmp = GCONST(28.f);
    else if (tmp < -GCONST(28.f))
        tmp = -GCONST(28.f);
    return (celt_glog)tmp;
}

static OAC_INLINE celt_glog oaci_fine_energy_offset(int q2, int extra, int prev) {
    celt_glog offset;
    offset = IVSHR32(2*q2 + 1, extra - DB_SHIFT + 1) - GCONST(.5f);
    return offset>>prev;
}

static OAC_INLINE celt_glog oaci_finalise_energy_offset(int q2, int fine_bits) {
    return (ISHL32(q2, DB_SHIFT) - GCONST(.5f))>>(fine_bits + 1);
}

void oaci_quant_coarse_energy(const CELTMode *m, int start, int end,
                         const celt_glog *eBands, celt_glog *oldEBands, oac_int32 budget,
                         celt_glog *error, ec_enc *enc, int C, int LM, int nbAvailableBytes,
                         int lfe) {
    const unsigned char *prob_model = e_prob_model[LM];
    int i, c;
    oac_int64 prev[OAC_MAX_CHANNELS];
    celt_glog max_decay;
    oac_int32 tell;

    /* Initialize prev array for all channels */
    for (c = 0; c < C; c++)
        prev[c] = 0;

    max_decay = GCONST(16.f);
    if (end - start > 10) {
        max_decay = ISHL32(IMIN(max_decay>>(DB_SHIFT - 3), nbAvailableBytes), DB_SHIFT - 3);
    }
    if (lfe)
        max_decay = GCONST(3.f);

    /* Encode at a fixed coarse resolution */
    for (i = start; i < end; i++) {
        c = 0;
        do {
            int bits_left;
            int qi;
            celt_glog x;
            oac_int64 f;
            oac_int64 err;
            celt_glog decay_bound;
            celt_sig_assert(c < OAC_MAX_CHANNELS);
            x = eBands[i + c*m->nbEBands];
            f = (oac_int64)x - prev[c];
            /* Rounding to nearest integer here is really important! */
            qi = (int)((f + GCONST(.5f))>>DB_SHIFT);
            decay_bound = MAXG(-GCONST(28.f), oldEBands[i + c*m->nbEBands] - max_decay);
            /* Prevent the energy from going down too quickly (e.g. for bands
               that have just one bin) */
            if (qi < 0 && x < decay_bound) {
                qi += (int)(((oac_int64)decay_bound - x)>>DB_SHIFT);
                if (qi > 0)
                    qi = 0;
            }
            /* If we don't have enough bits to encode all the energy, just assume
                something safe. */
            tell = oaci_ec_tell(enc);
            bits_left = budget - tell - 3*C*(end - i);
            if (i != start && bits_left < 30) {
                if (bits_left < 24)
                    qi = IMIN(1, qi);
                if (bits_left < 16)
                    qi = IMAX(-1, qi);
            }
            if (lfe && i >= 2)
                qi = IMIN(qi, 0);
            if (budget - tell >= 15) {
                int pi;
                pi = 2*IMIN(i, 20);
                oaci_ec_laplace_encode(enc, &qi,
                  prob_model[pi]<<7, prob_model[pi + 1]<<6);
            } else if (budget - tell >= 2) {
                qi = IMAX(-1, IMIN(qi, 1));
                oaci_ec_enc_icdf(enc, 2*qi^-(qi < 0), small_energy_icdf, 2);
            } else if (budget - tell >= 1) {
                qi = IMAX(-1, IMIN(0, qi));
                oaci_ec_enc_bit_logp(enc, -qi, 1);
            } else
                qi = -1;
            err = f - (oac_int64)qi*((oac_int64)1<<DB_SHIFT);
            if (err > GCONST(64.f))
                err = GCONST(64.f);
            else if (err < -GCONST(64.f))
                err = -GCONST(64.f);
            error[i + c*m->nbEBands] = (celt_glog)err;
            oldEBands[i + c*m->nbEBands] = oaci_coarse_energy_step(&prev[c], qi);
        } while (++c < C);
    }
}

void oaci_quant_fine_energy(const CELTMode *m, int start, int end, celt_glog *oldEBands, celt_glog *error, int *prev_quant,
                       int *extra_quant, ec_enc *enc, int C) {
    int i, c;
    /* Encode finer resolution */
    for (i = start; i < end; i++) {
        oac_int16 extra, prev;
        if (extra_quant[i] <= 0)
            continue;
        extra = 1<<extra_quant[i];
        if (oaci_ec_tell(enc) + C*extra_quant[i] > (oac_int32)enc->storage*8) continue;
        prev = (prev_quant != NULL) ? prev_quant[i] : 0;
        c = 0;
        do {
            int q2;
            celt_glog offset;
            /* Has to be without rounding */
            q2 = IVSHR32(error[i + c*m->nbEBands] + (GCONST(.5f)>>prev), DB_SHIFT - extra_quant[i] - prev);
            if (q2 > extra - 1)
                q2 = extra - 1;
            if (q2 < 0)
                q2 = 0;
            oaci_ec_enc_bits(enc, q2, extra_quant[i]);
            offset = oaci_fine_energy_offset(q2, extra_quant[i], prev);
            oldEBands[i + c*m->nbEBands] += offset;
            error[i + c*m->nbEBands] -= offset;
        } while (++c < C);
    }
}

void oaci_quant_energy_finalise(const CELTMode *m, int start, int end, celt_glog *oldEBands, celt_glog *error,
                           int *fine_quant, int *fine_priority, int bits_left, ec_enc *enc, int C) {
    int i, prio, c;

    /* Use up the remaining bits */
    for (prio = 0; prio < 2; prio++) {
        for (i = start; i < end && bits_left >= C ; i++) {
            if (fine_quant[i] >= MAX_FINE_BITS || fine_priority[i] != prio)
                continue;
            c = 0;
            do {
                int q2;
                celt_glog offset;
                q2 = error[i + c*m->nbEBands] < 0 ? 0 : 1;
                oaci_ec_enc_bits(enc, q2, 1);
                offset = oaci_finalise_energy_offset(q2, fine_quant[i]);
                if (oldEBands != NULL) oldEBands[i + c*m->nbEBands] += offset;
                error[i + c*m->nbEBands] -= offset;
                bits_left--;
            } while (++c < C);
        }
    }
}

void oaci_unquant_coarse_energy(const CELTMode *m, int start, int end, celt_glog *oldEBands, ec_dec *dec, int C,
                           int LM) {
    const unsigned char *prob_model = e_prob_model[LM];
    int i, c;
    oac_int64 prev[OAC_MAX_CHANNELS];
    oac_int32 budget;
    oac_int32 tell;

    /* Initialize prev array for all channels */
    for (c = 0; c < C; c++)
        prev[c] = 0;

    budget = dec->storage*8;

    /* Decode at a fixed coarse resolution */
    for (i = start; i < end; i++) {
        c = 0;
        do {
            int qi;
            /* Multi-channel ambisonics support: c can now be up to OAC_MAX_CHANNELS */
            celt_sig_assert(c < OAC_MAX_CHANNELS);
            tell = oaci_ec_tell(dec);
            if (budget - tell >= 15) {
                int pi;
                pi = 2*IMIN(i, 20);
                qi = oaci_ec_laplace_decode(dec,
                  prob_model[pi]<<7, prob_model[pi + 1]<<6);
            } else if (budget - tell >= 2) {
                qi = oaci_ec_dec_icdf(dec, small_energy_icdf, 2);
                qi = (qi>>1)^-(qi&1);
            } else if (budget - tell >= 1) {
                qi = -oaci_ec_dec_bit_logp(dec, 1);
            } else
                qi = -1;
            oldEBands[i + c*m->nbEBands] = oaci_coarse_energy_step(&prev[c], qi);
        } while (++c < C);
    }
}

void oaci_unquant_fine_energy(const CELTMode *m, int start, int end, celt_glog *oldEBands, int *prev_quant, int *extra_quant,
                         ec_dec *dec, int C) {
    int i, c;
    /* Decode finer resolution */
    for (i = start; i < end; i++) {
        oac_int16 extra, prev;
        extra = extra_quant[i];
        if (extra_quant[i] <= 0)
            continue;
        if (oaci_ec_tell(dec) + C*extra_quant[i] > (oac_int32)dec->storage*8) continue;
        prev = (prev_quant != NULL) ? prev_quant[i] : 0;
        c = 0;
        do {
            int q2;
            celt_glog offset;
            q2 = oaci_ec_dec_bits(dec, extra);
            offset = oaci_fine_energy_offset(q2, extra, prev);
            oldEBands[i + c*m->nbEBands] += offset;
        } while (++c < C);
    }
}

void oaci_unquant_energy_finalise(const CELTMode *m, int start, int end, celt_glog *oldEBands, int *fine_quant,
                             int *fine_priority, int bits_left, ec_dec *dec, int C) {
    int i, prio, c;

    /* Use up the remaining bits */
    for (prio = 0; prio < 2; prio++) {
        for (i = start; i < end && bits_left >= C ; i++) {
            if (fine_quant[i] >= MAX_FINE_BITS || fine_priority[i] != prio)
                continue;
            c = 0;
            do {
                int q2;
                celt_glog offset;
                q2 = oaci_ec_dec_bits(dec, 1);
                offset = oaci_finalise_energy_offset(q2, fine_quant[i]);
                if (oldEBands != NULL) oldEBands[i + c*m->nbEBands] += offset;
                bits_left--;
            } while (++c < C);
        }
    }
}

void oaci_amp2Log2(const CELTMode *m, int effEnd, int end,
              celt_ener *bandE, celt_glog *bandLogE, int C) {
    int c, i;
    c = 0;
    do {
        for (i = 0; i < effEnd; i++) {
#ifdef FIXED_POINT
            /* Compensate for bandE[] being Q12 but oaci_celt_log2_db() taking a Q14 input. */
            bandLogE[i + c*m->nbEBands] =
                oaci_celt_log2_db(bandE[i + c*m->nbEBands])
                - ISHL32((celt_glog)oaci_eMeans[i], DB_SHIFT - 4) + GCONST(2.f);
#else
            float lg = oaci_celt_log2(bandE[i + c*m->nbEBands]);
            if (!(lg > -32.f))
                lg = -32.f;
            else if (lg > 32.f)
                lg = 32.f;
            bandLogE[i + c*m->nbEBands] =
                oaci_float2int(lg*(float)((oac_int32)1<<DB_SHIFT))
                - ISHL32((celt_glog)oaci_eMeans[i], DB_SHIFT - 4);
#endif
        }
        for (i = effEnd; i < end; i++)
            bandLogE[c*m->nbEBands + i] = -GCONST(14.f);
    } while (++c < C);
}
