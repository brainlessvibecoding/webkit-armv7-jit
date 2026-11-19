/*
 * Copyright (C) 2022 Apple Inc. All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY CANON INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL CANON INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#pragma once

#include <JavaScriptCore/JSArray.h>
#include <JavaScriptCore/JSCInlines.h>
#include <JavaScriptCore/StrongInlines.h>
#include <JavaScriptCore/ThrowScope.h>
#include <array>
#include <optional>

namespace WebCore {

// Reads the array of objects that one of our builtin functions returned, without calling anything a page can replace.
template<unsigned expectedLength>
std::optional<std::array<JSC::Strong<JSC::JSObject>, expectedLength>> getInternalBuiltinResultObjects(JSC::JSGlobalObject& globalObject, JSC::JSValue value)
{
    if (!value || !value.isObject()) [[unlikely]]
        return { };
    auto* object = JSC::asObject(value);
    if (!JSC::isJSArray(object)) [[unlikely]]
        return { };
    auto* array = JSC::asArray(object);
    if (array->length() != expectedLength) [[unlikely]]
        return { };

    auto& vm = JSC::getVM(&globalObject);
    auto scope = DECLARE_THROW_SCOPE(vm);
    std::array<JSC::Strong<JSC::JSObject>, expectedLength> result;
    for (unsigned index = 0; index < expectedLength; ++index) {
        auto element = array->getDirectIndex(&globalObject, index);
        RETURN_IF_EXCEPTION(scope, { });
        if (!element || !element.isObject()) [[unlikely]]
            return { };
        result[index] = JSC::Strong<JSC::JSObject> { vm, JSC::asObject(element) };
    }
    return result;
}

} // namespace WebCore
