/*
 *  Copyright (C) 2025 Igalia S.L. All rights reserved.
 *  Copyright (C) 2025 Metrological Group B.V.
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation; either
 *  version 2 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Lesser General Public License for more details.
 *
 *  You should have received a copy of the GNU Lesser General Public
 *  License along with this library; if not, write to the Free Software
 *  Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 */

#pragma once

#if USE(LIBRICE)

#include "MessageReceiver.h"
#include "MessageSender.h"
#include "SharedPreferencesForWebProcess.h"
#include "WebPageProxyIdentifier.h"
#include "WebProcess.h"
#include "WorkQueueMessageReceiver.h"
#include <WebCore/Document.h>
#include <WebCore/GStreamerIceAgent.h>
#include <WebCore/RTCIceComponent.h>
#include <WebCore/RTCIceConnectionState.h>
#include <WebCore/SharedMemory.h>
#include <wtf/ThreadSafeWeakPtr.h>
#include <wtf/WorkQueue.h>

namespace IPC {
class Connection;
class Decoder;
}

namespace WebKit {

struct RiceBackendIdentifierType { };

using RiceBackendIdentifier = ObjectIdentifier<RiceBackendIdentifierType>;

class RiceBackendProxy : public IPC::MessageSender, public WebCore::RiceBackend, public ThreadSafeRefCountedAndCanMakeThreadSafeWeakPtr<RiceBackendProxy, WTF::DestructionThread::MainRunLoop> {
public:
    static RefPtr<RiceBackendProxy> create(WebPageProxyIdentifier, WebCore::RiceBackendClient&);
    ~RiceBackendProxy();

    void ref() const { ThreadSafeRefCountedAndCanMakeThreadSafeWeakPtr::ref(); }
    void deref() const { ThreadSafeRefCountedAndCanMakeThreadSafeWeakPtr::deref(); }

    void didReceiveMessage(IPC::Connection&, IPC::Decoder&);

private:
    // The connection keeps its receivers alive, so it gets this object instead of the backend.
    class MessageReceiver final : public IPC::WorkQueueMessageReceiver<WTF::DestructionThread::Any> {
    public:
        static Ref<MessageReceiver> create(RiceBackendProxy& backend) { return adoptRef(*new MessageReceiver(backend)); }

    private:
        explicit MessageReceiver(RiceBackendProxy& backend)
            : m_backend(backend)
        {
        }

        void didReceiveMessage(IPC::Connection&, IPC::Decoder&) final;

        const ThreadSafeWeakPtr<RiceBackendProxy> m_backend;
    };

    static WorkQueue& messageQueueSingleton();

    RiceBackendProxy(Ref<IPC::Connection>&&, WebPageProxyIdentifier, RiceBackendIdentifier, WebCore::RiceBackendClient&);

    // RiceBackend (Web -> Network)
    void resolveAddress(const String&, WebCore::RiceBackend::ResolveAddressCallback&&) final;

    WebCore::ExceptionOr<String> resolveAddressSync(const String&) final;

    void send(unsigned, WebCore::RTCIceProtocol, String&&, String&&, WebCore::SharedMemory::Handle&&) final;
    WebCore::RiceGatherResult gatherSocketAddresses(WebCore::ScriptExecutionContextIdentifier, unsigned, unsigned, unsigned) final;

    void finalizeStream(unsigned) final;
    void setSocketTypeOfService(unsigned, unsigned) final;
    void allocateSocket(unsigned, unsigned, WebCore::RTCIceProtocol, String&&, String&&) final;
    void removeSocket(unsigned, unsigned, WebCore::RTCIceProtocol, String&&, String&&) final;

    void refRiceBackend() final { ref(); }
    void derefRiceBackend() final { deref(); }

    // RiceBackendClient (Network -> Web), called in the message queue.
    void notifyIncomingData(unsigned, WebCore::RTCIceProtocol, String&&, String&&, std::span<const uint8_t>);
    void allocatedSocket(unsigned, unsigned, WebCore::RTCIceProtocol, String&&, String&&, String&&);
    void tcpClosed(unsigned, String&&, String&&);
    void tcpCongested(unsigned, bool);

    // MessageSender
    IPC::Connection* messageSenderConnection() const final;
    uint64_t messageSenderDestinationID() const final;

    const Ref<IPC::Connection> m_connection;
    WebPageProxyIdentifier m_webPageProxyID;
    const RefPtr<WebCore::RiceBackendClient> m_client;
    const RiceBackendIdentifier m_identifier;
};

} // namespace WebKit

#endif // USE(LIBRICE)
