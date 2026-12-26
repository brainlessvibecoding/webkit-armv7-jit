/*
 * Copyright (C) 2026 Constantino
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

// Compiled for ARMv8, whatever the rest of WebKit is for: nothing with inline functions may be included here.
#include <arm_neon.h>
#include <cstddef>
#include <cstdint>

namespace WTF {

void processSHA1BlocksARMv8(uint32_t* hash, const uint8_t* blocks, size_t blockCount);

// Four of the 80 rounds. W has the last 16 words of the message schedule.
template<int step>
static inline __attribute__((always_inline)) void processRounds(uint32x4_t& abcd, uint32_t& e, uint32x4_t (&w)[4])
{
    constexpr uint32_t k = step < 5 ? 0x5a827999 : step < 10 ? 0x6ed9eba1 : step < 15 ? 0x8f1bbcdc : 0xca62c1d6;

    if constexpr (step >= 4)
        w[step % 4] = vsha1su1q_u32(vsha1su0q_u32(w[step % 4], w[(step + 1) % 4], w[(step + 2) % 4]), w[(step + 3) % 4]);

    auto input = vaddq_u32(w[step % 4], vdupq_n_u32(k));
    auto nextE = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    if constexpr (step < 5)
        abcd = vsha1cq_u32(abcd, e, input);
    else if constexpr (step >= 10 && step < 15)
        abcd = vsha1mq_u32(abcd, e, input);
    else
        abcd = vsha1pq_u32(abcd, e, input);
    e = nextE;

    if constexpr (step < 19)
        processRounds<step + 1>(abcd, e, w);
}

void processSHA1BlocksARMv8(uint32_t* hash, const uint8_t* blocks, size_t blockCount)
{
    auto abcd = vld1q_u32(hash);
    auto e = hash[4];

    for (; blockCount; --blockCount, blocks += 64) {
        uint32x4_t w[4];
        for (int i = 0; i < 4; ++i)
            w[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(blocks + 16 * i)));

        auto previousABCD = abcd;
        auto previousE = e;
        processRounds<0>(abcd, e, w);
        abcd = vaddq_u32(abcd, previousABCD);
        e += previousE;
    }

    vst1q_u32(hash, abcd);
    hash[4] = e;
}

} // namespace WTF
