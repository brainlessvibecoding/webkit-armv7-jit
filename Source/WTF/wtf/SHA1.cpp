/*
 * Copyright (C) 2011 Google Inc. All rights reserved.
 * Copyright (C) 2015-2023 Apple Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met:
 *
 *     * Redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer.
 *     * Redistributions in binary form must reproduce the above
 * copyright notice, this list of conditions and the following disclaimer
 * in the documentation and/or other materials provided with the
 * distribution.
 *     * Neither the name of Google Inc. nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include <wtf/SHA1.h>

#include <cstddef>
#include <wtf/Assertions.h>
#include <wtf/HexNumber.h>
#include <wtf/StdLibExtras.h>
#include <wtf/text/CString.h>
#include <wtf/text/WTFString.h>

#if CPU(ARM_NEON) && CPU(ARM) && OS(LINUX)
#include <asm/hwcap.h>
#include <sys/auxv.h>
#endif

#if USE(CF)
#include <wtf/cf/VectorCF.h>
#endif

namespace WTF {

#if PLATFORM(COCOA)

SHA1::SHA1()
{
ALLOW_DEPRECATED_DECLARATIONS_BEGIN
    CC_SHA1_Init(&m_context);
ALLOW_DEPRECATED_DECLARATIONS_END
}

void SHA1::addBytes(std::span<const std::byte> input)
{
ALLOW_DEPRECATED_DECLARATIONS_BEGIN
    CC_SHA1_Update(&m_context, input.data(), input.size());
ALLOW_DEPRECATED_DECLARATIONS_END
}

void SHA1::computeHash(Digest& hash)
{
ALLOW_DEPRECATED_DECLARATIONS_BEGIN
    CC_SHA1_Final(hash.data(), &m_context);
ALLOW_DEPRECATED_DECLARATIONS_END
}

#else

// A straightforward SHA-1 implementation based on RFC 3174.
// http://www.ietf.org/rfc/rfc3174.txt
// The names of functions and variables (such as "a", "b", and "f") follow notations in RFC 3174.

static constexpr size_t blockSize = 64;

static inline uint32_t rotateLeft(int n, uint32_t x)
{
    ASSERT(n >= 0 && n < 32);
    return (x << n) | (x >> (32 - n));
}

static void processBlock(std::array<uint32_t, 5>& hash, std::span<const uint8_t, blockSize> block)
{
    // The last 16 words of the message schedule.
    std::array<uint32_t, 16> w;
    for (size_t t = 0; t < 16; ++t)
        w[t] = (block[t * 4] << 24) | (block[t * 4 + 1] << 16) | (block[t * 4 + 2] << 8) | block[t * 4 + 3];

    auto [a, b, c, d, e] = hash;

    auto round = [&](size_t t, uint32_t f, uint32_t k) ALWAYS_INLINE_LAMBDA {
        if (t >= 16)
            w[t % 16] = rotateLeft(1, w[(t - 3) % 16] ^ w[(t - 8) % 16] ^ w[(t - 14) % 16] ^ w[t % 16]);
        uint32_t temp = rotateLeft(5, a) + f + e + w[t % 16] + k;
        e = d;
        d = c;
        c = rotateLeft(30, b);
        b = a;
        a = temp;
    };

    for (size_t t = 0; t < 20; ++t)
        round(t, (b & c) | (~b & d), 0x5a827999);
    for (size_t t = 20; t < 40; ++t)
        round(t, b ^ c ^ d, 0x6ed9eba1);
    for (size_t t = 40; t < 60; ++t)
        round(t, (b & c) | (b & d) | (c & d), 0x8f1bbcdc);
    for (size_t t = 60; t < 80; ++t)
        round(t, b ^ c ^ d, 0xca62c1d6);

    hash[0] += a;
    hash[1] += b;
    hash[2] += c;
    hash[3] += d;
    hash[4] += e;
}

#if CPU(ARM_NEON) && CPU(ARM) && OS(LINUX)
void processSHA1BlocksARMv8(uint32_t* hash, const uint8_t* blocks, size_t blockCount);
#endif

static void processBlocks(std::array<uint32_t, 5>& hash, std::span<const uint8_t> blocks)
{
    ASSERT(!(blocks.size() % blockSize));

#if CPU(ARM_NEON) && CPU(ARM) && OS(LINUX)
    static const bool hasSHA1Instructions = getauxval(AT_HWCAP2) & HWCAP2_SHA1;
    if (hasSHA1Instructions) {
        processSHA1BlocksARMv8(hash.data(), blocks.data(), blocks.size() / blockSize);
        return;
    }
#endif

    for (; !blocks.empty(); skip(blocks, blockSize))
        processBlock(hash, blocks.first<blockSize>());
}

SHA1::SHA1()
{
    reset();
}

void SHA1::addBytes(std::span<const std::byte> input)
{
    m_totalBytes += input.size();

    auto bytes = asBytes(input);
    if (m_cursor) {
        auto head = consumeSpan(bytes, std::min(bytes.size(), blockSize - m_cursor));
        memcpySpan(std::span { m_buffer }.subspan(m_cursor), head);
        m_cursor += head.size();
        if (m_cursor < blockSize)
            return;
        processBlock();
    }

    processBlocks(m_hash, consumeSpan(bytes, bytes.size() - bytes.size() % blockSize));

    memcpySpan(std::span { m_buffer }, bytes);
    m_cursor = bytes.size();
}

void SHA1::computeHash(Digest& digest)
{
    finalize();

    for (size_t i = 0; i < 5; ++i) {
        // Treat hashValue as a big-endian value.
        uint32_t hashValue = m_hash[i];
        for (int j = 0; j < 4; ++j) {
            digest[4 * i + (3 - j)] = hashValue & 0xFF;
            hashValue >>= 8;
        }
    }

    reset();
}

void SHA1::finalize()
{
    ASSERT(m_cursor < 64);
    m_buffer[m_cursor++] = 0x80;
    if (m_cursor > 56) {
        // Pad out to next block.
        while (m_cursor < 64)
            m_buffer[m_cursor++] = 0x00;
        processBlock();
    }

    for (size_t i = m_cursor; i < 56; ++i)
        m_buffer[i] = 0x00;

    // Write the length as a big-endian 64-bit value.
    uint64_t bits = m_totalBytes * 8;
    for (int i = 0; i < 8; ++i) {
        m_buffer[56 + (7 - i)] = bits & 0xFF;
        bits >>= 8;
    }
    m_cursor = 64;
    processBlock();
}

void SHA1::processBlock()
{
    ASSERT(m_cursor == 64);

    processBlocks(m_hash, m_buffer);
    m_cursor = 0;
}

void SHA1::reset()
{
    m_cursor = 0;
    m_totalBytes = 0;
    m_hash[0] = 0x67452301;
    m_hash[1] = 0xefcdab89;
    m_hash[2] = 0x98badcfe;
    m_hash[3] = 0x10325476;
    m_hash[4] = 0xc3d2e1f0;

    // Clear the buffer after use in case it's sensitive.
    m_buffer.fill(0);
}

#endif

void SHA1::addUTF8Bytes(StringView string)
{
    if (string.containsOnlyASCII()) {
        if (string.is8Bit())
            addBytes(string.span8());
        else
            addBytes(String::make8Bit(string.span16()).span8());
    } else
        addBytes(string.utf8().span());
}

#if USE(CF)
void SHA1::addUTF8Bytes(CFStringRef string)
{
    if (auto characters = CFStringGetASCIICStringSpan(string); characters.data()) {
        addBytes(byteCast<uint8_t>(characters));
        return;
    }

    constexpr size_t bufferSize = 1024;
    if (size_t length = CFStringGetLength(string); length <= bufferSize) {
        std::array<UInt8, bufferSize> buffer;
        CFIndex usedBufferLength = 0;
        CFStringGetBytes(string, CFRangeMake(0, length), kCFStringEncodingASCII, 0, false, buffer.data(), buffer.size(), &usedBufferLength);
        if (length == static_cast<size_t>(usedBufferLength)) {
            addBytes(std::span { buffer }.first(length));
            return;
        }
    }

    addUTF8Bytes(String(string));
}
#endif // USE(CF)

CString SHA1::hexDigest(const Digest& digest)
{
    return toHexCString(digest);
}

CString SHA1::computeHexDigest()
{
    Digest digest;
    computeHash(digest);
    return hexDigest(digest);
}

} // namespace WTF
