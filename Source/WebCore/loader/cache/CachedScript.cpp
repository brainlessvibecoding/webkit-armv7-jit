/*
    Copyright (C) 1998 Lars Knoll (knoll@mpi-hd.mpg.de)
    Copyright (C) 2001 Dirk Mueller (mueller@kde.org)
    Copyright (C) 2002 Waldo Bastian (bastian@kde.org)
    Copyright (C) 2006 Samuel Weinig (sam.weinig@gmail.com)
    Copyright (C) 2004-2025 Apple Inc. All rights reserved.

    This library is free software; you can redistribute it and/or
    modify it under the terms of the GNU Library General Public
    License as published by the Free Software Foundation; either
    version 2 of the License, or (at your option) any later version.

    This library is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
    Library General Public License for more details.

    You should have received a copy of the GNU Library General Public License
    along with this library; see the file COPYING.LIB.  If not, write to
    the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
    Boston, MA 02110-1301, USA.

    This class provides all functionality needed for loading images, style sheets and html
    pages from the web. It has a memory cache for these objects.
*/

#include "config.h"
#include "CachedScript.h"

#include "CachedResourceClient.h"
#include "CachedResourceRequest.h"
#include "CommonVM.h"
#include "Document.h"
#include "FrameDestructionObserverInlines.h"
#include "LoaderStrategy.h"
#include "PlatformStrategies.h"
#include "SharedBuffer.h"
#include "TextResourceDecoder.h"
#include <JavaScriptCore/BytecodeEncoding.h>
#include <JavaScriptCore/CachedBytecode.h>
#include <JavaScriptCore/JSLock.h>
#include <JavaScriptCore/SourceProvider.h>

#if PLATFORM(MAC)
#include <wtf/cocoa/RuntimeApplicationChecksCocoa.h>
#endif

namespace WebCore {

// What the disk cache keeps beside a script: this header and the output of JSC's encoder, which is read in place and
// checks nothing but the version of JSC. The network process gives it out only with the script whose bytes it was made
// from and finds damaged data. The header tells whether those bytes were decoded to the same text.
struct ScriptBytecodeHeader {
    static constexpr uint32_t currentMagic = 0x5742434a;
    static constexpr uint32_t currentVersion = 1;

    uint32_t magic;
    uint32_t version;
    uint32_t sourceLength;
    uint32_t sourceHashAndIs8Bit;
};
static_assert(!(sizeof(ScriptBytecodeHeader) % alignof(std::max_align_t)));

// Functions are compiled when they are first called: wait for those that the page needs to start.
static constexpr Seconds storeBytecodeDelay { 8_s };
static constexpr Seconds storeBytecodeRetryDelay { 2_s };

// But some pages never finish loading.
static constexpr Seconds storeBytecodeDuringLoadDelay { 60_s };

// Encoding takes the main thread for 0.3 s with a script of 9 MB on a Cortex-A55: do it when nobody waits for the page.
static bool shouldDelayStoringBytecode(MonotonicTime requestTime)
{
    constexpr auto interactionTimeout = 4_s;
    auto now = MonotonicTime::now();
    if (now - platformStrategies()->loaderStrategy()->lastUserInputTime() < interactionTimeout)
        return true;

    if (now - requestTime > storeBytecodeDuringLoadDelay)
        return false;
    for (auto& document : Document::allDocuments()) {
        if (document->frame() && document->readyState() != Document::ReadyState::Complete)
            return true;
    }
    return false;
}

static ScriptBytecodeHeader makeHeader(StringView source, unsigned hash)
{
    return {
        ScriptBytecodeHeader::currentMagic,
        ScriptBytecodeHeader::currentVersion,
        static_cast<uint32_t>(source.length()),
        hash << 1 | source.is8Bit()
    };
}

CachedScript::CachedScript(CachedResourceRequest&& request, PAL::SessionID sessionID, const CookieJar* cookieJar, ScriptTrackingPrivacyProtectionsEnabled requiresPrivacyProtections)
    : CachedResource(WTF::move(request), request.options().destination == FetchOptionsDestination::Json ? Type::JSON : Type::Script, sessionID, cookieJar)
    , m_requiresPrivacyProtections(requiresPrivacyProtections == ScriptTrackingPrivacyProtectionsEnabled::Yes)
    , m_decoder(TextResourceDecoder::create("text/javascript"_s, request.charset()))
{
}

CachedScript::~CachedScript() = default;

RefPtr<TextResourceDecoder> CachedScript::protectedDecoder() const
{
    return m_decoder;
}

void CachedScript::setEncoding(const String& chs)
{
    protectedDecoder()->setEncoding(chs, TextResourceDecoder::EncodingFromHTTPHeader);
}

ASCIILiteral CachedScript::encoding() const
{
    return protectedDecoder()->encoding().name();
}

StringView CachedScript::script(ShouldDecodeAsUTF8Only shouldDecodeAsUTF8Only)
{
    if (!m_data)
        return emptyString();

    if (RefPtr data = m_data; !data->isContiguous())
        m_data = data->makeContiguous();

    Ref contiguousData = downcast<SharedBuffer>(*m_data);
    if (m_decodingState == NeverDecoded
        && PAL::TextEncoding(encoding()).isByteBasedEncoding()
        && contiguousData->size()
        && charactersAreAllASCII(contiguousData->span())) {

        {
            Locker locker { m_lock };
            m_decodingState = DataAndDecodedStringHaveSameBytes;
        }

        // If the encoded and decoded data are the same, there is no decoded data cost!
        setDecodedSize(0);
        stopDecodedDataDeletionTimer();

        m_scriptHash = StringHasher::computeHashAndMaskTop8Bits(contiguousData->span());
    }

    if (m_decodingState == DataAndDecodedStringHaveSameBytes)
        return { byteCast<Latin1Character>(contiguousData->span()) };

    bool shouldForceRedecoding = m_wasForceDecodedAsUTF8 != (shouldDecodeAsUTF8Only == ShouldDecodeAsUTF8Only::Yes);
    if (!m_script || shouldForceRedecoding) {
        ASSERT(contiguousData->span().size() == encodedSize());
        String result;
        if (shouldDecodeAsUTF8Only == ShouldDecodeAsUTF8Only::Yes) {
            Ref forceUTF8Decoder = TextResourceDecoder::create("text/javascript"_s, PAL::UTF8Encoding());
            forceUTF8Decoder->setAlwaysUseUTF8();
            result = forceUTF8Decoder->decodeAndFlush(contiguousData->span());
        } else
            result = protectedDecoder()->decodeAndFlush(contiguousData->span());


        if (m_decodingState == NeverDecoded || shouldForceRedecoding)
            m_scriptHash = result.hash();
        ASSERT(!m_scriptHash || m_scriptHash == result.hash());

        {
            Locker locker { m_lock };
            m_script = WTF::move(result);
            m_decodingState = DataAndDecodedStringHaveDifferentBytes;
            m_wasForceDecodedAsUTF8 = shouldDecodeAsUTF8Only == ShouldDecodeAsUTF8Only::Yes;
        }
        setDecodedSize(m_script.sizeInBytes());
    }

    restartDecodedDataDeletionTimer();
    return m_script;
}

JSC::CodeBlockHash CachedScript::codeBlockHashConcurrently(int startOffset, int endOffset, JSC::CodeSpecializationKind kind, ShouldDecodeAsUTF8Only shouldDecodeAsUTF8Only)
{
    Locker locker { m_lock };
    auto data = m_data;
    if (!data)
        return JSC::CodeBlockHash { emptyString(), emptyString(), kind };

    switch (m_decodingState) {
    case NeverDecoded: {
        // This is rare, but unfortunately, when running CodeBlockHash concurrently, CachedScript was not decoding the source code.
        // Thus, we need to decode them and need to compute. This is costly, but fine as CodeBlockHash is only used for debugging.
        if (!data->isContiguous())
            data = data->makeContiguous();
        Ref contiguousData = downcast<SharedBuffer>(*data);

        if (PAL::TextEncoding(encoding()).isByteBasedEncoding() && contiguousData->size() && charactersAreAllASCII(contiguousData->span())) {
            StringView entireSource { byteCast<Latin1Character>(contiguousData->span()) };
            return JSC::CodeBlockHash { entireSource.substring(startOffset, endOffset - startOffset), entireSource, kind };
        }

        String result;
        if (shouldDecodeAsUTF8Only == ShouldDecodeAsUTF8Only::Yes) {
            Ref forceUTF8Decoder = TextResourceDecoder::create("text/javascript"_s, PAL::UTF8Encoding());
            forceUTF8Decoder->setAlwaysUseUTF8();
            result = forceUTF8Decoder->decodeAndFlush(contiguousData->span());
        } else {
            auto decoder = TextResourceDecoder::create(protectedDecoder()->contentType(), protectedDecoder()->encoding(), protectedDecoder()->usesEncodingDetector());
            result = decoder->decodeAndFlush(contiguousData->span());
        }

        StringView entireSource { result };
        return JSC::CodeBlockHash { entireSource.substring(startOffset, endOffset - startOffset), entireSource, kind };
    }
    case DataAndDecodedStringHaveSameBytes: {
        StringView entireSource { byteCast<Latin1Character>(downcast<SharedBuffer>(*data).span()) };
        return JSC::CodeBlockHash { entireSource.substring(startOffset, endOffset - startOffset), entireSource, kind };
    }

    case DataAndDecodedStringHaveDifferentBytes: {
        StringView entireSource { m_script };
        return JSC::CodeBlockHash { entireSource.substring(startOffset, endOffset - startOffset), entireSource, kind };
    }
    }
    return { };
}

unsigned CachedScript::scriptHash(ShouldDecodeAsUTF8Only shouldDecodeAsUTF8Only)
{
    if (m_decodingState == NeverDecoded || (m_decodingState == DataAndDecodedStringHaveDifferentBytes && m_wasForceDecodedAsUTF8 != (shouldDecodeAsUTF8Only == ShouldDecodeAsUTF8Only::Yes)))
        script(shouldDecodeAsUTF8Only);
    return m_scriptHash;
}

void CachedScript::finishLoading(const FragmentedSharedBuffer* data, const NetworkLoadMetrics& metrics)
{
    if (data) {
        m_data = data->makeContiguous();
        setEncodedSize(data->size());
    } else {
        m_data = nullptr;
        setEncodedSize(0);
    }
    CachedResource::finishLoading(data, metrics);
}

void CachedScript::didReceiveBytecode(ResourceLoaderIdentifier identifier, RefPtr<SharedBuffer>&& bytecode)
{
    m_identifierForStoringBytecode = identifier;
    m_bytecode = WTF::move(bytecode);
}

RefPtr<JSC::CachedBytecode> CachedScript::cachedBytecode(StringView source, unsigned hash)
{
    RefPtr bytecode = m_bytecode;
    if (!bytecode)
        return nullptr;

    auto data = bytecode->span();
    if (data.size() > sizeof(ScriptBytecodeHeader) && !(reinterpret_cast<uintptr_t>(data.data()) % alignof(std::max_align_t))) {
        auto header = makeHeader(source, hash);
        if (equalSpans(asByteSpan(header), data.first(sizeof(ScriptBytecodeHeader)))) {
            return JSC::CachedBytecode::create([bytecode = bytecode.releaseNonNull()] {
                return bytecode->span().subspan(sizeof(ScriptBytecodeHeader));
            });
        }
    }

    // Decoded with another encoding.
    m_bytecode = nullptr;
    return nullptr;
}

void CachedScript::storeBytecodeSoon(const JSC::SourceProvider& provider)
{
    if (!m_identifierForStoringBytecode || m_storeBytecodeTimer)
        return;

    m_providerForStoringBytecode = &provider;
    m_storeBytecodeTimer = makeUnique<Timer>([this, requestTime = MonotonicTime::now()] {
        if (shouldDelayStoringBytecode(requestTime)) {
            m_storeBytecodeTimer->startOneShot(storeBytecodeRetryDelay);
            return;
        }
        storeBytecode();
    });
    m_storeBytecodeTimer->startOneShot(storeBytecodeDelay);
}

void CachedScript::storeBytecode()
{
    // The provider keeps this alive.
    RefPtr provider = std::exchange(m_providerForStoringBytecode, nullptr);
    auto identifier = *std::exchange(m_identifierForStoringBytecode, std::nullopt);

    Ref vm = commonVM();
    RefPtr<JSC::CachedBytecode> bytecode;
    {
        JSC::JSLockHolder lock(vm);
        bytecode = JSC::encodeBytecode(vm, *provider);
    }
    if (!bytecode || !bytecode->size())
        return;

    auto header = makeHeader(provider->source(), provider->hash());
    Vector<uint8_t> data;
    data.reserveInitialCapacity(sizeof(header) + bytecode->size());
    data.append(asByteSpan(header));
    data.append(bytecode->span());
    platformStrategies()->loaderStrategy()->storeScriptBytecode(identifier, SharedBuffer::create(WTF::move(data)));
}

void CachedScript::destroyDecodedData()
{
    {
        Locker locker { m_lock };
        m_script = String();
    }
    setDecodedSize(0);
}

void CachedScript::setBodyDataFrom(const CachedResource& resource)
{
    ASSERT(resource.type() == type());
    auto& script = downcast<const CachedScript>(resource);

    CachedResource::setBodyDataFrom(resource);

    {
        Locker locker { m_lock };
        m_script = script.m_script;
        m_scriptHash = script.m_scriptHash;
        m_wasForceDecodedAsUTF8 = script.m_wasForceDecodedAsUTF8;
        m_decodingState = script.m_decodingState;
        m_decoder = script.m_decoder;
    }
}

} // namespace WebCore
