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
    BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF SUCH DAMAGE.
*/

#ifdef HAVE_CONFIG_H
# include "config.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "arch.h"
#include "modes.h"
#include "quant_bands.h"
#include "rate.h"
#include "entenc.h"
#include "entdec.h"

#define MAX_BANDS 25
#define MAX_TEST_CH 16
#define MAX_BUF_BYTES 512

static oac_uint32 prng_state = 0x12345678u;

static oac_uint32 next_rand(void) {
    prng_state = prng_state*1664525u + 1013904223u;
    return prng_state;
}

static oac_uint64 fnv1a_u32(oac_uint64 h, oac_uint32 v) {
    int k;
    for (k = 0; k < 4; k++) {
        h ^= (oac_uint64)((v>>(8*k))&0xffu);
        h *= (oac_uint64)0x01000193u | ((oac_uint64)0x00000100u<<32);
    }
    return h;
}

static int test_basic_constants(void) {
    if (sizeof(celt_glog) != 4) {
        fprintf(stderr, "Unexpected sizeof(celt_glog): %lu\n", (unsigned long)sizeof(celt_glog));
        return 1;
    }
    if (DB_SHIFT != 24) {
        fprintf(stderr, "Unexpected DB_SHIFT: %d\n", DB_SHIFT);
        return 1;
    }
    if (GCONST(1.f) != (1<<24) || GCONST(.5f) != (1<<23) || GCONST(28.f) != (28<<24)) {
        fprintf(stderr, "Unexpected GCONST values\n");
        return 1;
    }
    if (ISHL32(-1, 24) != -(1<<24)
        || IPSHR32(-GCONST(1.6f), 24) != -2
        || IPSHR32(-GCONST(1.4f), 24) != -1
        || IVSHR32(3, -22) != (3<<22)
        || IVSHR32(GCONST(.5f), 23) != 1
        || IABS32(-GCONST(5.f)) != GCONST(5.f)) {
        fprintf(stderr, "Unexpected integer helper results\n");
        return 1;
    }
    return 0;
}

static int test_roundtrip_and_statelessness(oac_uint64 *hash) {
    static const int band_counts[2] = {21, 25};
    static const int start_vals[2] = {0, 17};
    static const int ch_vals[4] = {1, 2, 4, 16};
    static const int budgets[7] = {1, 2, 4, 8, 16, 40, 200};
    int bi, si, ci, lm, li, bui, pat;

    for (bi = 0; bi < 2; bi++) {
        CELTMode mode;
        int nbEBands = band_counts[bi];
        memset(&mode, 0, sizeof(mode));
        mode.nbEBands = nbEBands;

        for (si = 0; si < 2; si++) {
            int start = start_vals[si];
            int end = nbEBands;
            for (lm = 0; lm < 4; lm++) {
                for (ci = 0; ci < 4; ci++) {
                    int C = ch_vals[ci];
                    for (li = 0; li < 2; li++) {
                        int lfe = li;
                        if (lfe && (C != 1 || start != 0))
                            continue;
                        for (bui = 0; bui < 7; bui++) {
                            int nbytes = budgets[bui];
                            for (pat = 0; pat < 4; pat++) {
                                unsigned char buf[MAX_BUF_BYTES];
                                ec_enc enc;
                                ec_dec dec1, dec2;
                                celt_glog eBands[MAX_TEST_CH*MAX_BANDS];
                                celt_glog enc_oldE[MAX_TEST_CH*MAX_BANDS];
                                celt_glog dec_oldE1[MAX_TEST_CH*MAX_BANDS];
                                celt_glog dec_oldE2[MAX_TEST_CH*MAX_BANDS];
                                celt_glog error[MAX_TEST_CH*MAX_BANDS];
                                int fine_quant[MAX_BANDS];
                                int fine_priority[MAX_BANDS];
                                int prev_quant[MAX_BANDS];
                                int extra_quant[MAX_BANDS];
                                int c, i;
                                int bits_left;

                                for (c = 0; c < C; c++) {
                                    for (i = 0; i < nbEBands; i++) {
                                        int idx = i + c*nbEBands;
                                        oac_int32 r = (oac_int32)(next_rand()>>3) - (1<<28);
                                        if (pat == 0) {
                                            /* Normal range around [-16, +16] */
                                            eBands[idx] = r;
                                        } else if (pat == 1) {
                                            /* Extreme high / low energies */
                                            eBands[idx] = ((i + c)&1) ? GCONST(35.f) : -GCONST(38.f);
                                        } else if (pat == 2) {
                                            /* Large jumps */
                                            eBands[idx] = ((i&1) ? GCONST(25.f) : -GCONST(25.f)) + (r>>4);
                                        } else {
                                            /* Near half-integer boundaries */
                                            int base = (int)(next_rand()%41u) - 20;
                                            eBands[idx] = ISHL32(base, DB_SHIFT) + GCONST(.5f) + (oac_int32)(next_rand()%5u) - 2;
                                        }
                                        /* Previous frame energy for encoder decay_bound */
                                        enc_oldE[idx] = (oac_int32)(next_rand()>>4) - GCONST(8.f);
                                        /* Decoder 1 starts zeroed; decoder 2 starts poisoned */
                                        dec_oldE1[idx] = 0;
                                        dec_oldE2[idx] = ((i + c)&1) ? GCONST(27.f) : -GCONST(27.f);
                                    }
                                }

                                for (i = 0; i < nbEBands; i++) {
                                    fine_quant[i] = (int)(next_rand()%(MAX_FINE_BITS + 1));
                                    fine_priority[i] = (int)(next_rand()&1u);
                                    prev_quant[i] = (int)(next_rand()%4u);
                                    extra_quant[i] = (int)(next_rand()%5u);
                                }

                                memset(buf, 0, sizeof(buf));
                                oaci_ec_enc_init(&enc, buf, nbytes);

                                /* 1. Coarse energy */
                                oaci_quant_coarse_energy(&mode, start, end, eBands, enc_oldE,
                                    nbytes*8, error, &enc, C, lm, nbytes, lfe);

                                /* 2. Fine energy (normal NULL prev_quant and non-NULL prev_quant) */
                                if ((pat&1) == 0) {
                                    oaci_quant_fine_energy(&mode, start, end, enc_oldE, error,
                                        NULL, fine_quant, &enc, C);
                                    bits_left = nbytes*8 - oaci_ec_tell(&enc);
                                    oaci_quant_energy_finalise(&mode, start, end, enc_oldE, error,
                                        fine_quant, fine_priority, bits_left, &enc, C);
                                } else {
                                    oaci_quant_fine_energy(&mode, start, end, enc_oldE, error,
                                        prev_quant, extra_quant, &enc, C);
                                }

                                oaci_ec_enc_done(&enc);

                                oaci_ec_dec_init(&dec1, buf, nbytes);
                                oaci_ec_dec_init(&dec2, buf, nbytes);

                                /* Check coarse decode matches and is independent of initial oldEBands */
                                oaci_unquant_coarse_energy(&mode, start, end, dec_oldE1, &dec1, C, lm);
                                oaci_unquant_coarse_energy(&mode, start, end, dec_oldE2, &dec2, C, lm);

                                for (c = 0; c < C; c++) {
                                    for (i = start; i < end; i++) {
                                        int idx = i + c*nbEBands;
                                        if (dec_oldE1[idx] != dec_oldE2[idx]) {
                                            fprintf(stderr, "Statelessness failure: nb=%d start=%d lm=%d C=%d bytes=%d c=%d i=%d (%d vs %d)\n",
                                                nbEBands, start, lm, C, nbytes, c, i, (int)dec_oldE1[idx], (int)dec_oldE2[idx]);
                                            return 1;
                                        }
                                        if (dec_oldE1[idx] < -GCONST(28.f) || dec_oldE1[idx] > GCONST(28.f)) {
                                            fprintf(stderr, "Coarse clamp violated: %d\n", (int)dec_oldE1[idx]);
                                            return 1;
                                        }
                                    }
                                }

                                /* Finish fine + finalise decode */
                                if ((pat&1) == 0) {
                                    oaci_unquant_fine_energy(&mode, start, end, dec_oldE1,
                                        NULL, fine_quant, &dec1, C);
                                    bits_left = nbytes*8 - oaci_ec_tell(&dec1);
                                    oaci_unquant_energy_finalise(&mode, start, end, dec_oldE1,
                                        fine_quant, fine_priority, bits_left, &dec1, C);
                                } else {
                                    oaci_unquant_fine_energy(&mode, start, end, dec_oldE1,
                                        prev_quant, extra_quant, &dec1, C);
                                }

                                if (oaci_ec_tell(&enc) != oaci_ec_tell(&dec1) || enc.rng != dec1.rng) {
                                    fprintf(stderr, "Range coder mismatch: tell %d vs %d, rng %u vs %u\n",
                                        oaci_ec_tell(&enc), oaci_ec_tell(&dec1),
                                        (unsigned)enc.rng, (unsigned)dec1.rng);
                                    return 1;
                                }

                                for (c = 0; c < C; c++) {
                                    for (i = start; i < end; i++) {
                                        int idx = i + c*nbEBands;
                                        if (enc_oldE[idx] != dec_oldE1[idx]) {
                                            fprintf(stderr, "Enc/Dec energy mismatch: nb=%d start=%d lm=%d C=%d lfe=%d bytes=%d pat=%d c=%d i=%d (%d vs %d)\n",
                                                nbEBands, start, lm, C, lfe, nbytes, pat, c, i,
                                                (int)enc_oldE[idx], (int)dec_oldE1[idx]);
                                            return 1;
                                        }
                                        *hash = fnv1a_u32(*hash, (oac_uint32)dec_oldE1[idx]);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    return 0;
}

static int test_fuzzed_bitstreams(oac_uint64 *hash) {
    static const int ch_vals[4] = {1, 2, 4, 16};
    int iter;
    CELTMode mode;

    memset(&mode, 0, sizeof(mode));
    for (iter = 0; iter < 2000; iter++) {
        unsigned char buf[128];
        celt_glog oldE[MAX_TEST_CH*MAX_BANDS];
        int fine_quant[MAX_BANDS];
        int fine_priority[MAX_BANDS];
        ec_dec dec;
        int nbytes, lm, C, start, end, c, i;
        int bits_left;

        mode.nbEBands = (iter&1) ? 25 : 21;
        start = (iter%5 == 0) ? 17 : 0;
        end = mode.nbEBands;
        lm = iter&3;
        C = ch_vals[(iter>>2)&3];
        nbytes = 1 + (int)(next_rand()%128u);

        if (iter < 16) {
            /* Adversarial extreme bytes: all 0x00, all 0xFF, 0x55, 0xAA */
            static const unsigned char fills[4] = {0x00, 0xff, 0x55, 0xaa};
            memset(buf, fills[iter&3], (size_t)nbytes);
        } else {
            for (i = 0; i < nbytes; i++)
                buf[i] = (unsigned char)(next_rand()>>24);
        }

        for (i = 0; i < mode.nbEBands; i++) {
            fine_quant[i] = (int)(next_rand()%(MAX_FINE_BITS + 1));
            fine_priority[i] = (int)(next_rand()&1u);
        }

        oaci_ec_dec_init(&dec, buf, nbytes);
        oaci_unquant_coarse_energy(&mode, start, end, oldE, &dec, C, lm);

        for (c = 0; c < C; c++) {
            for (i = start; i < end; i++) {
                celt_glog v = oldE[i + c*mode.nbEBands];
                if (v < -GCONST(28.f) || v > GCONST(28.f)) {
                    fprintf(stderr, "Fuzzed coarse energy out of clamp: iter=%d v=%d\n", iter, (int)v);
                    return 1;
                }
                *hash = fnv1a_u32(*hash, (oac_uint32)v);
            }
        }

        oaci_unquant_fine_energy(&mode, start, end, oldE, NULL, fine_quant, &dec, C);
        bits_left = nbytes*8 - oaci_ec_tell(&dec);
        oaci_unquant_energy_finalise(&mode, start, end, oldE, fine_quant, fine_priority, bits_left, &dec, C);

        for (c = 0; c < C; c++) {
            for (i = start; i < end; i++) {
                *hash = fnv1a_u32(*hash, (oac_uint32)oldE[i + c*mode.nbEBands]);
            }
        }
    }
    return 0;
}

int main(void) {
    const oac_uint64 expected_hash =
        ((oac_uint64)0x1654ba61u<<32) | (oac_uint64)0x51007048u;
    oac_uint64 hash = ((oac_uint64)0xcbf29ce4u<<32) | (oac_uint64)0x84222325u;

    if (test_basic_constants())
        return 1;
    if (test_roundtrip_and_statelessness(&hash))
        return 1;
    if (test_fuzzed_bitstreams(&hash))
        return 1;

    if (hash != expected_hash) {
        fprintf(stderr, "Cross-build bit-exact hash mismatch: got 0x%08x%08x, expected 0x%08x%08x\n",
            (unsigned)(hash>>32), (unsigned)(hash&0xffffffffu),
            (unsigned)(expected_hash>>32), (unsigned)(expected_hash&0xffffffffu));
        return 1;
    }

    printf("test_unit_quant_bands passed (hash: 0x%08x%08x)\n",
        (unsigned)(hash>>32), (unsigned)(hash&0xffffffffu));
    return 0;
}
