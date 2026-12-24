/*
 *  Copyright (C) 2025 Igalia S.L. All rights reserved.
 *  Copyright (C) 2025 Metrological Group B.V.
 *  Copyright (C) 2024 Matthew Waters <matthew@centricular.com>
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

#include "config.h"
#include "RiceBackend.h"

#if USE(LIBRICE)

#include "NetworkConnectionToWebProcess.h"
#include "RiceBackendProxyMessages.h"

#include <WebCore/RiceUtilities.h>
#include <WebCore/RiceVersioning.h>
#include <array>
#include <rice-io.h>
#include <wtf/CompletionHandler.h>
#include <wtf/StdLibExtras.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/glib/GUniquePtr.h>
#include <wtf/glib/RunLoopSourcePriority.h>
#include <wtf/glib/WTFGType.h>
#include <wtf/text/StringBuilder.h>

#define MESSAGE_CHECK(assertion) MESSAGE_CHECK_BASE(assertion, protect(messageSenderConnection()))
#define MESSAGE_CHECK_COMPLETION(assertion, completion) MESSAGE_CHECK_COMPLETION_BASE(assertion, protect(messageSenderConnection()), completion)

struct SocketAllocationData {
    ThreadSafeWeakPtr<WebKit::RiceBackend> backend;
    unsigned streamId;
    unsigned componentId;
    WebCore::RTCIceProtocol protocol;
    String from;
    String to;
};
WEBKIT_DEFINE_ASYNC_DATA_STRUCT(SocketAllocationData);

namespace WTF {
WTF_DEFINE_GPTR_DELETER(SocketAllocationData, destroySocketAllocationData);
}

namespace WebKit {
using namespace WebCore;

static constexpr unsigned maximumPacketsPerDispatch = 64;
static constexpr unsigned maximumCachedAddresses = 1024;

// How often a congested connection is looked at, for the first two seconds and after that.
static constexpr Seconds tcpCongestionCheckInterval = 20_ms;
static constexpr Seconds tcpCongestionLateCheckInterval = 100_ms;
static constexpr unsigned maximumFrequentTcpCongestionChecks = 100;

// A connection starts slowly, and after a pause too: the first key frame seems to need long although it doesn't.
static constexpr Seconds minimumTcpDelayDuration = 200_ms;

// Media is late when more than this waits on a TCP connection. The time is an estimate that misses a peer that doesn't
// read, and a key frame alone can be 64 KB.
bool RiceBackend::isTcpCongestionStarting(unsigned streamId, RiceSockets* sockets, const RiceAddress* from, const RiceAddress* to)
{
    uint32_t delay;
    if (rice_sockets_get_tcp_unsent(sockets, from, to, &delay) > 128 * KB)
        return true;

    if (delay <= 300) {
        m_delayedStreams.remove(streamId);
        return false;
    }

    auto now = MonotonicTime::now();
    return now - m_delayedStreams.add(streamId, now).iterator->value >= minimumTcpDelayDuration;
}

static bool isTcpCongestionContinuing(RiceSockets* sockets, const RiceAddress* from, const RiceAddress* to)
{
    uint32_t delay;
    return rice_sockets_get_tcp_unsent(sockets, from, to, &delay) > 32 * KB || delay > 100;
}

struct RecvSource {
    GSource source;
    Atomic<bool> needsDispatch;
};

static gboolean recvSourcePrepare(GSource* base, gint* timeout)
{
    auto source = reinterpret_cast<RecvSource*>(base);
    *timeout = -1;
    return source->needsDispatch.loadRelaxed();
}

static gboolean recvSourceCheck(GSource* base)
{
    auto source = reinterpret_cast<RecvSource*>(base);
    return source->needsDispatch.loadRelaxed();
}

static gboolean recvSourceDispatch(GSource* base, GSourceFunc callback, gpointer data)
{
    auto source = reinterpret_cast<RecvSource*>(base);

    // This needs to be before the callback to ensure that any later recvSourceWakeup() either in
    // the callback, or just after it can cause another wakeup to occur.
    source->needsDispatch.exchange(false);

    return callback ? callback(data) : G_SOURCE_CONTINUE;
}

static void recvSourceWakeup(GSource* base)
{
    auto source = reinterpret_cast<RecvSource*>(base);
    auto context = g_source_get_context(base);
    source->needsDispatch.exchange(true);

    if (context)
        g_main_context_wakeup(context);
}

static void recvSourceFinalize(GSource*)
{
}

static GSourceFuncs recvSourceEventFunctions = {
    recvSourcePrepare,
    recvSourceCheck,
    recvSourceDispatch,
    recvSourceFinalize,
    nullptr, nullptr
};

static GRefPtr<GSource> recvSourceNew()
{
    auto source = adoptGRef(g_source_new(&recvSourceEventFunctions, sizeof(RecvSource)));
    g_source_set_priority(source.get(), RunLoopSourcePriority::AsyncIONetwork);
    g_source_set_name(source.get(), "[WebKit] ICE Agent recv loop");

    auto recvSource = reinterpret_cast<RecvSource*>(source.get());
    recvSource->needsDispatch.exchange(true);

    return source;
}

struct RecvSourceData {
    ThreadSafeWeakPtr<RiceBackend> backend;
    unsigned streamId;
};
WEBKIT_DEFINE_ASYNC_DATA_STRUCT(RecvSourceData);

WTF_MAKE_TZONE_ALLOCATED_IMPL(RiceBackend);

void RiceBackend::initialize(NetworkConnectionToWebProcess& connectionToWebProcess, WebKit::WebPageProxyIdentifier&&, CompletionHandler<void(RefPtr<RiceBackend>&&)>&& completionHandler)
{
    Ref backend = RiceBackend::create(connectionToWebProcess);
    completionHandler(WTF::move(backend));
}

RiceBackend::RiceBackend(NetworkConnectionToWebProcess& connection)
    : m_connection(connection)
    , m_ipcConnection(connection.connection())
{
    static Atomic<uint32_t> counter = 0;
    auto id = counter.load();
    auto threadName = makeString("webrtc-rice-"_s, id);
    counter.exchangeAdd(1);

    m_runLoop = RunLoop::create(ASCIILiteral::fromLiteralUnsafe(threadName.ascii().data()));
}

RiceBackend::~RiceBackend()
{
    Vector<unsigned> streamIds;
    {
        Locker locker { m_socketsLock };
        streamIds = copyToVector(m_sockets.keys());
    }
    for (auto streamId : streamIds)
        finalizeStream(streamId);

    m_runLoop->dispatch([] {
        RunLoop::currentSingleton().stop();
    });
}

IPC::Connection* RiceBackend::messageSenderConnection() const
{
    return m_connection ? &m_connection->connection() : nullptr;
}

uint64_t RiceBackend::messageSenderDestinationID() const
{
    return identifier().toUInt64();
}

std::optional<SharedPreferencesForWebProcess> RiceBackend::sharedPreferencesForWebProcess() const
{
    if (auto connectionToWebProcess = m_connection.get())
        return connectionToWebProcess->sharedPreferencesForWebProcess();

    return std::nullopt;
}

bool RiceBackend::isValidStreamId(unsigned streamId)
{
    return decltype(m_sockets)::isValidKey(streamId);
}

GRefPtr<RiceSockets> RiceBackend::getSocketsForStream(unsigned streamId)
{
    Locker locker { m_socketsLock };
    auto it = m_sockets.find(streamId);
    return it != m_sockets.end() ? it->value.sockets : nullptr;
}

GRefPtr<GSource> RiceBackend::getRecvSourceForStream(unsigned streamId)
{
    Locker locker { m_socketsLock };
    auto it = m_sockets.find(streamId);
    return it != m_sockets.end() ? it->value.source : nullptr;
}

void RiceBackend::notifyIncomingData(unsigned streamId, WebCore::RTCIceProtocol protocol, const String& from, const String& to, std::span<const uint8_t> data)
{
    m_ipcConnection->send(Messages::RiceBackendProxy::NotifyIncomingData { streamId, protocol, from, to, data }, messageSenderDestinationID());
}

void RiceBackend::notifyTcpClosed(unsigned streamId, const String& from, const String& to)
{
    m_ipcConnection->send(Messages::RiceBackendProxy::TcpClosed { streamId, from, to }, messageSenderDestinationID());
}

struct ResolveAddressData {
    RiceBackend::ResolveCallback callback;
};
WEBKIT_DEFINE_ASYNC_DATA_STRUCT(ResolveAddressData);

void RiceBackend::resolveAddress(const String& address, ResolveCallback&& completionHandler)
{
    auto resolver = adoptGRef(g_resolver_get_default());
    auto data = createResolveAddressData();
    data->callback = WTF::move(completionHandler);
    g_resolver_lookup_by_name_async(resolver.get(), address.utf8().data(), nullptr,
        reinterpret_cast<GAsyncReadyCallback>(+[](GResolver* resolver, GAsyncResult* result, gpointer userData) {
            auto data = reinterpret_cast<ResolveAddressData*>(userData);
            auto callback = WTF::move(data->callback);
            destroyResolveAddressData(data);

            GUniqueOutPtr<GError> error;
            GList* addresses = g_resolver_lookup_by_name_finish(resolver, result, &error.outPtr());
            if (!addresses) {
                auto message = makeString("Unable to resolve address: "_s, String::fromUTF8(error->message));
                callback(makeUnexpected(ExceptionData { ExceptionCode::NetworkError, message }));
                return;
            }

            // FIXME: We should use all addresses, not only the first one. https://bugs.webkit.org/show_bug.cgi?id=312254
            GUniquePtr<char> address(g_inet_address_to_string(G_INET_ADDRESS(addresses->data)));
            g_resolver_free_addresses(addresses);
            callback(String::fromUTF8(address.get()));
        }), data);
}

void RiceBackend::resolveAddressSync(const String& address, ResolveCallback&& completionHandler)
{
    // Only the web process waits for the reply.
    resolveAddress(address, WTF::move(completionHandler));
}

void RiceBackend::sendData(unsigned streamId, WebCore::RTCIceProtocol protocol, const String& from, const String& to, WebCore::SharedMemory::Handle&& handle)
{
    MESSAGE_CHECK(isValidStreamId(streamId));

    auto sockets = getSocketsForStream(streamId);
    if (!sockets) [[unlikely]]
        return;

    if (m_addressCache.size() >= maximumCachedAddresses)
        m_addressCache.clear();

    const auto riceFrom = ensureRiceAddressFromCache(from);
    MESSAGE_CHECK(riceFrom);
    const auto riceTo = ensureRiceAddressFromCache(to);
    MESSAGE_CHECK(riceTo);

    RiceTransportType transport;
    switch (protocol) {
    case RTCIceProtocol::Udp:
        transport = RICE_TRANSPORT_TYPE_UDP;
        break;
    case RTCIceProtocol::Tcp:
        transport = RICE_TRANSPORT_TYPE_TCP;
        break;
    };

    auto sharedMemory = SharedMemory::map(WTF::move(handle), SharedMemory::Protection::ReadOnly);
    if (!sharedMemory)
        return;

    auto buffer = sharedMemory->createSharedBuffer(sharedMemory->size());
    auto result = rice_sockets_send(sockets.get(), transport, riceFrom, riceTo, buffer->span().data(), buffer->size());
    if (result != RICE_ERROR_SUCCESS)
        g_printerr("Failed to send data, error code: %d\n", static_cast<uint32_t>(result));

    if (transport == RICE_TRANSPORT_TYPE_TCP && !m_congestedStreams.contains(streamId)
        && isTcpCongestionStarting(streamId, sockets.get(), riceFrom, riceTo)) {
        m_congestedStreams.add(streamId);
        m_delayedStreams.remove(streamId);
        m_ipcConnection->send(Messages::RiceBackendProxy::TcpCongested { streamId, true }, messageSenderDestinationID());
        checkTcpCongestion(streamId, from, to, 1);
    }
}

void RiceBackend::checkTcpCongestion(unsigned streamId, const String& from, const String& to, unsigned count)
{
    auto interval = count > maximumFrequentTcpCongestionChecks ? tcpCongestionLateCheckInterval : tcpCongestionCheckInterval;
    RunLoop::mainSingleton().dispatchAfter(interval, [weakThis = ThreadSafeWeakPtr { *this }, streamId, from, to, count] {
        RefPtr self = weakThis.get();
        if (!self)
            return;

        // Nothing waits on a connection that was closed.
        auto sockets = self->getSocketsForStream(streamId);
        GUniquePtr<RiceAddress> riceFrom(riceAddressFromString(from));
        GUniquePtr<RiceAddress> riceTo(riceAddressFromString(to));
        if (sockets && isTcpCongestionContinuing(sockets.get(), riceFrom.get(), riceTo.get())) {
            self->checkTcpCongestion(streamId, from, to, count + 1);
            return;
        }

        self->m_congestedStreams.remove(streamId);
        self->m_ipcConnection->send(Messages::RiceBackendProxy::TcpCongested { streamId, false }, self->messageSenderDestinationID());
    });
}

void RiceBackend::finalizeStream(unsigned streamId)
{
    MESSAGE_CHECK(isValidStreamId(streamId));

    m_delayedStreams.remove(streamId);
    m_udpAddresses.removeIf([&](auto& keyValue) -> bool {
        auto& [key, addresses] = keyValue;
        if (key != streamId)
            return false;

        auto riceSockets = getSocketsForStream(streamId);
        for (auto& udpAddress : addresses)
            [[maybe_unused]] auto socket = adoptGRef(rice_sockets_remove_udp(riceSockets.get(), udpAddress.get()));

        return true;
    });

    SocketData data;
    {
        Locker locker { m_socketsLock };
        data = m_sockets.take(streamId);
    }
    for (auto& [localAddressString, remoteAddressString] : data.tcpAddresses) {
        GUniquePtr<RiceAddress> localAddress(riceAddressFromString(localAddressString));
        GUniquePtr<RiceAddress> remoteAddress(riceAddressFromString(remoteAddressString));
        [[maybe_unused]] auto socket = adoptGRef(rice_sockets_remove_tcp(data.sockets.get(), localAddress.get(), remoteAddress.get()));
    }
    if (data.source)
        g_source_destroy(data.source.get());
}

bool RiceBackend::receiveData(unsigned streamId, RiceSockets* sockets)
{
    RiceIoRecv recv;
    std::array<uint8_t, 16384> data;
    rice_sockets_recv(sockets, data.data(), data.size(), &recv);
    switch (recv.tag) {
    case RICE_IO_RECV_WOULD_BLOCK:
        return false;
    case RICE_IO_RECV_DATA: {
        // Anybody can send an empty datagram, there is nothing in it for the agent.
        if (!recv.data.len)
            break;
        auto from = riceAddressToString(recv.data.from);
        auto to = riceAddressToString(recv.data.to);
        auto protocol = toRTCIceProtocol(recv.data.transport);
        notifyIncomingData(streamId, protocol, from, to, std::span { data }.first(recv.data.len));
        break;
    }
    case RICE_IO_RECV_CLOSED: {
        // Only this TCP connection was closed by its peer, the other sockets of the stream are still in use.
        [[maybe_unused]] auto socket = adoptGRef(rice_sockets_remove_tcp(sockets, recv.closed.to, recv.closed.from));
        // The agent cannot use the candidates that need it any longer.
        notifyTcpClosed(streamId, riceAddressToString(recv.closed.to), riceAddressToString(recv.closed.from));
        break;
    }
    }
    rice_recv_clear(&recv);
    return true;
}

GRefPtr<RiceTcpListener> RiceBackend::listenForTcpConnections(unsigned streamId, const RiceAddress* address)
{
    auto recvData = createRecvSourceData();
    recvData->backend = this;
    recvData->streamId = streamId;
    auto listener = adoptGRef(rice_tcp_listen(address, [](RiceTcpSocket* rawSocket, void* userData) {
        auto socket = adoptGRef(rawSocket);
        auto recvData = reinterpret_cast<RecvSourceData*>(userData);
        RefPtr backend = recvData->backend.get();
        if (!backend)
            return;

        auto sockets = backend->getSocketsForStream(recvData->streamId);
        if (!sockets)
            return;

        rice_sockets_add_tcp(sockets.get(), socket.leakRef());
        backend->configureSockets();
    }, recvData, reinterpret_cast<RiceIoDestroy>(destroyRecvSourceData)));

    // rice-io takes ownership of the data only when it succeeds.
    if (!listener)
        destroyRecvSourceData(recvData);
    return listener;
}

void RiceBackend::gatherSocketAddresses(ScriptExecutionContextIdentifier identifier, unsigned streamId, unsigned minRtpPort, unsigned maxRtpPort, GatherSocketAddressesCallback&& completionHandler)
{
    MESSAGE_CHECK_COMPLETION(isValidStreamId(streamId), completionHandler({ }));

    if (getSocketsForStream(streamId)) {
        completionHandler({ });
        return;
    }

    HashMap<std::pair<String, RTCIceProtocol>, String> gatheredAddresses;
    Vector<std::pair<String, RTCIceProtocol>> turnAddresses;

    auto recvData2 = createRecvSourceData();
    recvData2->backend = this;
    recvData2->streamId = streamId;
    auto sockets = adoptGRef(rice_sockets_new_with_notify([](auto userData) {
        auto recvData = reinterpret_cast<RecvSourceData*>(userData);
        RefPtr backend = recvData->backend.get();
        if (!backend)
            return;
        if (auto recvSource = backend->getRecvSourceForStream(recvData->streamId))
            recvSourceWakeup(recvSource.get());
    }, recvData2, reinterpret_cast<GDestroyNotify>(destroyRecvSourceData)));

    Vector<GUniquePtr<RiceAddress>> udpAddresses;
    Vector<GRefPtr<RiceTcpListener>> tcpListeners;

    size_t totalInterfaces = 0;
    auto interfaces = rice_interfaces(&totalInterfaces);
    std::span<RiceAddress*> interfaceAddresses = WTF::unsafeMakeSpan(interfaces, totalInterfaces);

    // FIXME: Handle minRtpPort and maxRtpPort. https://bugs.webkit.org/show_bug.cgi?id=312255
    UNUSED_PARAM(minRtpPort);
    UNUSED_PARAM(maxRtpPort);

    for (size_t i = 0; i < totalInterfaces; i++) {
        auto ipAddress = riceAddressToString(interfaceAddresses[i], false);
        // mDNS address, not supported yet.
        auto name = emptyString();
        if (auto socket = rice_udp_socket_new(interfaceAddresses[i])) {
            GUniquePtr<RiceAddress> localAddress(rice_udp_socket_local_addr(socket));

            gatheredAddresses.add({ riceAddressToString(localAddress.get()).convertToLowercaseWithoutLocale(), WebCore::RTCIceProtocol::Udp }, name);
            udpAddresses.append(WTF::move(localAddress));
            rice_sockets_add_udp(sockets.get(), socket);
        }

        if (auto socket = rice_udp_socket_new(interfaceAddresses[i])) {
            GUniquePtr<RiceAddress> localAddress(rice_udp_socket_local_addr(socket));

            turnAddresses.append({ riceAddressToString(localAddress.get()).convertToLowercaseWithoutLocale(), WebCore::RTCIceProtocol::Udp });
            udpAddresses.append(WTF::move(localAddress));
            rice_sockets_add_udp(sockets.get(), socket);
        }
        if (auto tcpListener = listenForTcpConnections(streamId, interfaceAddresses[i])) {
            GUniquePtr<RiceAddress> localAddress(rice_tcp_listener_local_addr(tcpListener.get()));
            turnAddresses.append({ riceAddressToString(localAddress.get()).convertToLowercaseWithoutLocale(), WebCore::RTCIceProtocol::Tcp });
            tcpListeners.append(WTF::move(tcpListener));
        }

        if (auto tcpListener = listenForTcpConnections(streamId, interfaceAddresses[i])) {
            GUniquePtr<RiceAddress> localAddress(rice_tcp_listener_local_addr(tcpListener.get()));
            gatheredAddresses.add({ riceAddressToString(localAddress.get()).convertToLowercaseWithoutLocale(), WebCore::RTCIceProtocol::Tcp }, name);
            tcpListeners.append(WTF::move(tcpListener));
        }
    }

    if (interfaces)
        rice_addresses_free(interfaces, totalInterfaces);

    auto source = recvSourceNew();
    auto recvData = createRecvSourceData();
    recvData->backend = this;
    recvData->streamId = streamId;

    g_source_set_callback(source.get(), static_cast<GSourceFunc>([](auto userData) -> gboolean {
        auto sourceData = reinterpret_cast<RecvSourceData*>(userData);
        RefPtr backend = sourceData->backend.get();
        if (!backend)
            return G_SOURCE_REMOVE;

        auto sockets = backend->getSocketsForStream(sourceData->streamId);
        if (!sockets)
            return G_SOURCE_REMOVE;

        // rice-io notifies again about a readable socket only after a read of that socket, so read until nothing is left.
        auto* source = g_main_current_source();
        for (unsigned i = 0; i < maximumPacketsPerDispatch; i++) {
            if (!backend->receiveData(sourceData->streamId, sockets.get()))
                return G_SOURCE_CONTINUE;
            if (g_source_is_destroyed(source))
                return G_SOURCE_REMOVE;
        }

        recvSourceWakeup(source);
        return G_SOURCE_CONTINUE;
    }), recvData, reinterpret_cast<GDestroyNotify>(destroyRecvSourceData));

    {
        Locker locker { m_socketsLock };
        m_sockets.add(streamId, SocketData { WTF::move(sockets), source, WTF::move(tcpListeners), { } });
    }
    configureSockets();
    g_source_attach(source.get(), m_runLoop->mainContext());
    m_udpAddresses.add(streamId, WTF::move(udpAddresses));

    completionHandler({ WTF::move(gatheredAddresses), WTF::move(turnAddresses) });
}

const RiceAddress* RiceBackend::ensureRiceAddressFromCache(const String& address)
{
    if (address.isNull()) [[unlikely]]
        return nullptr;

    auto& result = m_addressCache.ensure(address, [address] {
        return riceAddressFromString(address);
    }).iterator->value;
    return result.get();
}

void RiceBackend::setSocketTypeOfService(unsigned streamId, unsigned value)
{
    MESSAGE_CHECK(isValidStreamId(streamId));

    auto sockets = getSocketsForStream(streamId);
    if (!sockets) [[unlikely]]
        return;

    rice_sockets_set_tos(sockets.get(), value);
}

void RiceBackend::allocateSocket(unsigned streamId, unsigned componentId, WebCore::RTCIceProtocol protocol, const String& from, const String& to)
{
    // Old rice-io versions lack socket close notifications support and socket timeout configuration support.
#if !RICE_CHECK_VERSION(0, 4, 3)
    return;
#endif

    MESSAGE_CHECK(isValidStreamId(streamId));

    if (protocol == WebCore::RTCIceProtocol::Udp)
        return;

    GUniquePtr<RiceAddress> remoteAddress(riceAddressFromString(to));
    MESSAGE_CHECK(remoteAddress);

    auto data = createSocketAllocationData();
    data->backend = this;
    data->streamId = streamId;
    data->componentId = componentId;
    data->protocol = protocol;
    data->from = from.isolatedCopy();
    data->to = to.isolatedCopy();

    rice_tcp_connect(remoteAddress.get(), [](RiceTcpSocket* rawSocket, void* userData) {
        auto socket = adoptGRef(rawSocket);
        GUniquePtr<SocketAllocationData> data(reinterpret_cast<SocketAllocationData*>(userData));
        RefPtr backend = data->backend.get();
        if (!backend)
            return;

        auto sockets = backend->getSocketsForStream(data->streamId);
        if (!sockets)
            return;

        // The address stays empty when the connection failed.
        auto localAddressString = emptyString();
        if (socket) {
            GUniquePtr<RiceAddress> localAddress(rice_tcp_socket_local_addr(socket.get()));
            localAddressString = riceAddressToString(localAddress.get());

            {
                Locker locker { backend->m_socketsLock };
                auto it = backend->m_sockets.find(data->streamId);
                if (it == backend->m_sockets.end())
                    return;
                it->value.tcpAddresses.append({ localAddressString.isolatedCopy(), data->to.isolatedCopy() });
            }

            rice_sockets_add_tcp(sockets.get(), socket.leakRef());
            backend->configureSockets();
        }

        // Sent the same way as the packets, which could otherwise arrive before it.
        backend->m_ipcConnection->send(Messages::RiceBackendProxy::AllocatedSocket { data->streamId, data->componentId, data->protocol, data->from, data->to, localAddressString }, backend->messageSenderDestinationID());
    }, data, nullptr);
}

void RiceBackend::removeSocket(unsigned streamId, unsigned componentId, WebCore::RTCIceProtocol protocol, const String& from, const String& to)
{
    MESSAGE_CHECK(isValidStreamId(streamId));

    if (protocol == WebCore::RTCIceProtocol::Udp)
        return;

    GUniquePtr<RiceAddress> localAddress(riceAddressFromString(from));
    MESSAGE_CHECK(localAddress);
    GUniquePtr<RiceAddress> remoteAddress(riceAddressFromString(to));
    MESSAGE_CHECK(remoteAddress);
    auto sockets = getSocketsForStream(streamId);
    if (!sockets)
        return;

    [[maybe_unused]] auto socket = adoptGRef(rice_sockets_remove_tcp(sockets.get(), localAddress.get(), remoteAddress.get()));

    Locker locker { m_socketsLock };
    auto it = m_sockets.find(streamId);
    if (it == m_sockets.end())
        return;
    it->value.tcpAddresses.removeFirstMatching([&](const auto& pair) -> bool {
        return pair.first == from && pair.second == to;
    });
}

void RiceBackend::configureSockets()
{
    // Setting same librice socket size options as LibWebRTC. 1MB for incoming streams and 256Kb for outgoing streams.
    static const uint32_t receiveBufferSize = 1048576;
    static const uint32_t sendBufferSize = 262144;
    Locker locker { m_socketsLock };
    for (auto& data : m_sockets.values()) {
        rice_sockets_set_buffer_sizes(data.sockets.get(), sendBufferSize, receiveBufferSize);
#if RICE_CHECK_VERSION(0, 4, 3)
        rice_sockets_set_timeouts(data.sockets.get(), 1000000, 1000000);
#endif
    }
}

} // namespace WebKit

#undef MESSAGE_CHECK_COMPLETION
#undef MESSAGE_CHECK

#endif // USE(LIBRICE)
