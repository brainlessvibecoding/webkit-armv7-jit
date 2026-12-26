/*
    Copyright (C) 1998 Lars Knoll (knoll@mpi-hd.mpg.de)
    Copyright (C) 2001 Dirk Mueller <mueller@kde.org>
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

#pragma once

#include <JavaScriptCore/CodeBlockHash.h>
#include <WebCore/CachedResource.h>
#include <WebCore/ResourceLoaderIdentifier.h>
#include <WebCore/Timer.h>
#include <wtf/Markable.h>

namespace JSC {
class CachedBytecode;
class SourceProvider;
}

namespace WebCore {

class TextResourceDecoder;

enum class ScriptTrackingPrivacyProtectionsEnabled : bool { No, Yes };

class CachedScript final : public CachedResource {
public:
    CachedScript(CachedResourceRequest&&, PAL::SessionID, const CookieJar*, ScriptTrackingPrivacyProtectionsEnabled);
    virtual ~CachedScript();

    enum class ShouldDecodeAsUTF8Only : bool { No, Yes };
    WEBCORE_EXPORT StringView script(ShouldDecodeAsUTF8Only = ShouldDecodeAsUTF8Only::No);
    WEBCORE_EXPORT unsigned scriptHash(ShouldDecodeAsUTF8Only = ShouldDecodeAsUTF8Only::No);
    WEBCORE_EXPORT JSC::CodeBlockHash codeBlockHashConcurrently(int startOffset, int endOffset, JSC::CodeSpecializationKind, ShouldDecodeAsUTF8Only);

    // Called when the script came from the disk cache, with the bytecode that an earlier load left there, if there is any.
    WEBCORE_EXPORT void didReceiveBytecode(ResourceLoaderIdentifier, RefPtr<SharedBuffer>&&);
    RefPtr<JSC::CachedBytecode> cachedBytecode(StringView source, unsigned hash);
    void storeBytecodeSoon(const JSC::SourceProvider&);

    bool requiresPrivacyProtections() const { return m_requiresPrivacyProtections; }

private:
    bool mayTryReplaceEncodedData() const final { return true; }

    void setEncoding(const String&) final;
    ASCIILiteral encoding() const final;
    const TextResourceDecoder* textResourceDecoder() const final { return m_decoder.get(); }
    RefPtr<TextResourceDecoder> protectedDecoder() const;
    void finishLoading(const FragmentedSharedBuffer*, const NetworkLoadMetrics&) final;

    void destroyDecodedData() final;

    void setBodyDataFrom(const CachedResource&) final;

    void storeBytecode();

    String m_script;
    unsigned m_scriptHash { 0 };
    bool m_wasForceDecodedAsUTF8 { false };
    bool m_requiresPrivacyProtections { false };

    enum DecodingState : uint8_t { NeverDecoded, DataAndDecodedStringHaveSameBytes, DataAndDecodedStringHaveDifferentBytes };
    DecodingState m_decodingState { NeverDecoded };

    mutable Lock m_lock;

    RefPtr<TextResourceDecoder> m_decoder;

    RefPtr<SharedBuffer> m_bytecode;
    Markable<ResourceLoaderIdentifier> m_identifierForStoringBytecode;
    RefPtr<const JSC::SourceProvider> m_providerForStoringBytecode;
    std::unique_ptr<Timer> m_storeBytecodeTimer;
};

} // namespace WebCore

SPECIALIZE_TYPE_TRAITS_BEGIN(WebCore::CachedScript) \
    static bool isType(const WebCore::CachedResource& resource) { return resource.type() == WebCore::CachedResource::Type::Script || resource.type() == WebCore::CachedResource::Type::JSON; } \
SPECIALIZE_TYPE_TRAITS_END()
