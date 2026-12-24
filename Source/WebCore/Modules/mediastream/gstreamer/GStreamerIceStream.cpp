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

#include "config.h"
#include "GStreamerIceStream.h"

#if USE(GSTREAMER_WEBRTC) && USE(LIBRICE)

#include "GRefPtrGStreamer.h"
#include "GRefPtrRice.h"
#include "RTCIceComponent.h"
#include "RiceUtilities.h"
#include "SharedBuffer.h"
#include <gst/webrtc/ice.h>
#include <gst/webrtc/webrtc.h>
#include <wtf/Lock.h>
#include <wtf/MonotonicTime.h>
#include <wtf/glib/GThreadSafeWeakPtr.h>
#include <wtf/glib/WTFGType.h>
#include <wtf/text/CString.h>
#include <wtf/text/WTFString.h>

using namespace WTF;
using namespace WebCore;

struct IceCredentials {
    CString ufrag;
    CString pwd;

    bool isSet() const { return !ufrag.isNull(); }
    friend bool operator==(const IceCredentials&, const IceCredentials&) = default;
};

struct IceGeneration {
    unsigned riceStreamId { 0 };
    GRefPtr<RiceStream> riceStream;
    IceCredentials localCredentials;
    IceCredentials remoteCredentials;
    bool gatheringStarted { false };
    bool isConnected { false };
};

typedef struct _WebKitGstIceStreamPrivate {
    GThreadSafeWeakPtr<WebKitGstIceAgent> agent;

    // The media stays on the current generation until the one of an ICE restart has selected a pair. The packets that
    // the peer sent before it switched as well arrive at the previous one.
    Lock generationsLock;
    IceGeneration current WTF_GUARDED_BY_LOCK(generationsLock);
    std::optional<IceGeneration> next WTF_GUARDED_BY_LOCK(generationsLock);
    Vector<IceGeneration> previous WTF_GUARDED_BY_LOCK(generationsLock);
    std::optional<unsigned> typeOfService WTF_GUARDED_BY_LOCK(generationsLock);

    GThreadSafeWeakPtr<GstWebRTCICETransport> rtpTransport;
    GThreadSafeWeakPtr<GstWebRTCICETransport> rtcpTransport;
} WebKitGstIceStreamPrivate;

typedef struct _WebKitGstIceStream {
    GstWebRTCICEStream parent;
    WebKitGstIceStreamPrivate* priv;
} WebKitGstIceStream;

typedef struct _WebKitGstIceStreamClass {
    GstWebRTCICEStreamClass parentClass;
} WebKitGstIceStreamClass;

GST_DEBUG_CATEGORY(webkit_webrtc_ice_stream_debug);
#define GST_CAT_DEFAULT webkit_webrtc_ice_stream_debug

WEBKIT_DEFINE_TYPE_WITH_CODE(WebKitGstIceStream, webkit_gst_webrtc_ice_stream, GST_TYPE_WEBRTC_ICE_STREAM, GST_DEBUG_CATEGORY_INIT(webkit_webrtc_ice_stream_debug, "webkitwebrtcricestream", 0, "WebRTC ICE stream"))

static GRefPtr<RiceStream> findRiceStream(const WebKitGstIceStream* stream, unsigned riceStreamId)
{
    auto priv = stream->priv;
    Locker locker { priv->generationsLock };
    if (priv->current.riceStreamId == riceStreamId)
        return priv->current.riceStream;
    if (priv->next && priv->next->riceStreamId == riceStreamId)
        return priv->next->riceStream;
    for (auto& generation : priv->previous) {
        if (generation.riceStreamId == riceStreamId)
            return generation.riceStream;
    }
    return nullptr;
}

bool webkitGstWebRTCIceStreamHasRiceStream(const WebKitGstIceStream* stream, unsigned riceStreamId)
{
    return findRiceStream(stream, riceStreamId);
}

bool webkitGstWebRTCIceStreamIsLatestRiceStream(const WebKitGstIceStream* stream, unsigned riceStreamId)
{
    auto priv = stream->priv;
    Locker locker { priv->generationsLock };
    return (priv->next ? priv->next->riceStreamId : priv->current.riceStreamId) == riceStreamId;
}

Vector<unsigned> webkitGstWebRTCIceStreamGetRiceStreamIds(const WebKitGstIceStream* stream)
{
    auto priv = stream->priv;
    Locker locker { priv->generationsLock };
    Vector<unsigned> ids { priv->current.riceStreamId };
    if (priv->next)
        ids.append(priv->next->riceStreamId);
    for (auto& generation : priv->previous)
        ids.append(generation.riceStreamId);
    return ids;
}

void webkitGstWebRTCIceStreamForgetRiceStream(const WebKitGstIceStream* stream, unsigned riceStreamId)
{
    auto priv = stream->priv;
    Locker locker { priv->generationsLock };
    priv->previous.removeFirstMatching([&](auto& generation) {
        return generation.riceStreamId == riceStreamId;
    });
}

GstWebRTCICETransport* webkitGstWebRTCIceStreamFindTransport(GstWebRTCICEStream* ice, GstWebRTCICEComponent component)
{
    auto stream = WEBKIT_GST_WEBRTC_ICE_STREAM(ice);
    auto agent = stream->priv->agent.get();
    if (!agent)
        return nullptr;

    switch (component) {
    case GST_WEBRTC_ICE_COMPONENT_RTP: {
        if (auto transport = stream->priv->rtpTransport.get())
            return transport.ref();
        auto transport = GST_WEBRTC_ICE_TRANSPORT(webkitGstWebRTCIceAgentCreateTransport(agent.get(), GThreadSafeWeakPtr(stream), RTCIceComponent::Rtp));
        stream->priv->rtpTransport.reset(transport);
        return transport;
    }
    case GST_WEBRTC_ICE_COMPONENT_RTCP: {
        if (auto transport = stream->priv->rtcpTransport.get())
            return transport.ref();
        auto transport = GST_WEBRTC_ICE_TRANSPORT(webkitGstWebRTCIceAgentCreateTransport(agent.get(), GThreadSafeWeakPtr(stream), RTCIceComponent::Rtcp));
        stream->priv->rtcpTransport.reset(transport);
        return transport;
    }
    }

    ASSERT_NOT_REACHED();
    return nullptr;
}

void webkitGstWebRTCIceStreamGatheringDone(const WebKitGstIceStream* ice, unsigned riceStreamId)
{
    if (!webkitGstWebRTCIceStreamIsLatestRiceStream(ice, riceStreamId))
        return;

    auto stream = WEBKIT_GST_WEBRTC_ICE_STREAM(ice);
    if (auto transport = stream->priv->rtpTransport.get())
        gst_webrtc_ice_transport_gathering_state_change(GST_WEBRTC_ICE_TRANSPORT(transport.get()), GST_WEBRTC_ICE_GATHERING_STATE_COMPLETE);
    if (auto transport = stream->priv->rtcpTransport.get())
        gst_webrtc_ice_transport_gathering_state_change(GST_WEBRTC_ICE_TRANSPORT(transport.get()), GST_WEBRTC_ICE_GATHERING_STATE_COMPLETE);
}

void webkitGstWebRTCIceStreamAddLocalGatheredCandidate(const WebKitGstIceStream* ice, unsigned riceStreamId, const RiceGatheredCandidate& candidate)
{
    GST_DEBUG_OBJECT(ice, "Local candidate gathered for stream %u on component %zu", riceStreamId, candidate.candidate.component_id);
    if (auto riceStream = findRiceStream(ice, riceStreamId))
        rice_stream_add_local_gathered_candidate(riceStream.get(), &candidate);
}

void webkitGstWebRTCIceStreamNewSelectedPair(const WebKitGstIceStream* ice, unsigned riceStreamId, const RiceAgentSelectedPair& pair)
{
    auto stream = WEBKIT_GST_WEBRTC_ICE_STREAM(ice);
    auto priv = stream->priv;
    std::optional<unsigned> replacedStreamId;
    {
        Locker locker { priv->generationsLock };
        if (priv->next && priv->next->riceStreamId == riceStreamId) {
            GST_DEBUG_OBJECT(ice, "ICE restarted, stream %u replaces %u", riceStreamId, priv->current.riceStreamId);
            replacedStreamId = priv->current.riceStreamId;
            priv->previous.append(std::exchange(priv->current, WTF::move(*priv->next)));
            priv->next = std::nullopt;
            priv->current.isConnected = true;
        } else if (priv->current.riceStreamId != riceStreamId)
            return;
    }

    auto transport = priv->rtpTransport.get();
    if (transport)
        webkitGstWebRTCIceTransportNewSelectedPair(WEBKIT_GST_WEBRTC_ICE_TRANSPORT(transport.get()), pair);

    if (!replacedStreamId)
        return;

    if (transport)
        gst_webrtc_ice_transport_connection_state_change(transport.get(), GST_WEBRTC_ICE_CONNECTION_STATE_CONNECTED);
    if (auto agent = priv->agent.get())
        webkitGstWebRTCIceAgentRetireRiceStream(agent.get(), ice, *replacedStreamId);
}

// During an ICE restart the state of the transport is the one of the generation that carries the media as long as it is
// connected, unless the restart fails.
static bool shouldReportComponentState(WebKitGstIceStreamPrivate* priv, unsigned riceStreamId, RiceComponentConnectionState& state)
{
    Locker locker { priv->generationsLock };
    if (priv->next && priv->next->riceStreamId == riceStreamId) {
        // The new pair reports that it is connected.
        if (state == RICE_COMPONENT_CONNECTION_STATE_CONNECTED)
            return false;
        return state == RICE_COMPONENT_CONNECTION_STATE_FAILED || !priv->current.isConnected;
    }

    if (priv->current.riceStreamId != riceStreamId)
        return false;

    priv->current.isConnected = state == RICE_COMPONENT_CONNECTION_STATE_CONNECTED;
    if (state == RICE_COMPONENT_CONNECTION_STATE_FAILED && priv->next && priv->next->localCredentials.isSet() && priv->next->remoteCredentials.isSet())
        state = RICE_COMPONENT_CONNECTION_STATE_CONNECTING;
    return true;
}

void webkitGstWebRTCIceStreamComponentStateChanged(const WebKitGstIceStream* ice, unsigned riceStreamId, const RiceAgentComponentStateChange& change)
{
    auto stream = WEBKIT_GST_WEBRTC_ICE_STREAM(ice);
    auto componentState = change.state;
    if (!shouldReportComponentState(stream->priv, riceStreamId, componentState))
        return;

    auto transport = stream->priv->rtpTransport.get();
    if (!transport) [[unlikely]] {
        GST_WARNING_OBJECT(ice, "No transport!");
        return;
    }

    ASCIILiteral state;
    GstWebRTCICEConnectionState gstState;
    switch (componentState) {
    case RICE_COMPONENT_CONNECTION_STATE_NEW:
        gstState = GST_WEBRTC_ICE_CONNECTION_STATE_NEW;
        state = "new"_s;
        break;
    case RICE_COMPONENT_CONNECTION_STATE_CONNECTING:
        gstState = GST_WEBRTC_ICE_CONNECTION_STATE_CHECKING;
        state = "checking"_s;
        break;
    case RICE_COMPONENT_CONNECTION_STATE_CONNECTED:
        gstState = GST_WEBRTC_ICE_CONNECTION_STATE_CONNECTED;
        state = "connected"_s;
        break;
    case RICE_COMPONENT_CONNECTION_STATE_FAILED:
        gstState = GST_WEBRTC_ICE_CONNECTION_STATE_FAILED;
        state = "failed"_s;
        break;
    }

    GST_DEBUG_OBJECT(ice, "Component state changed to %s", state.characters());
    gst_webrtc_ice_transport_connection_state_change(transport.get(), gstState);
}

static gboolean webkitGstWebRTCIceStreamGatherCandidates(GstWebRTCICEStream* ice)
{
    auto stream = WEBKIT_GST_WEBRTC_ICE_STREAM(ice);
    auto agent = stream->priv->agent.get();
    if (!agent)
        return FALSE;

    unsigned riceStreamId;
    GRefPtr<RiceStream> riceStream;
    std::optional<unsigned> typeOfService;
    {
        Locker locker { stream->priv->generationsLock };
        auto& generation = stream->priv->next ? *stream->priv->next : stream->priv->current;
        if (generation.gatheringStarted) {
            GST_DEBUG_OBJECT(ice, "Candidates were already gathered");
            return TRUE;
        }

        // The peer restarts ICE, our credentials come with the answer.
        if (stream->priv->next && !generation.localCredentials.isSet())
            return TRUE;

        generation.gatheringStarted = true;
        riceStreamId = generation.riceStreamId;
        riceStream = generation.riceStream;
        typeOfService = stream->priv->typeOfService;
    }

    if (auto transport = stream->priv->rtpTransport.get())
        gst_webrtc_ice_transport_gathering_state_change(transport.get(), GST_WEBRTC_ICE_GATHERING_STATE_GATHERING);

    if (auto transport = stream->priv->rtcpTransport.get())
        gst_webrtc_ice_transport_gathering_state_change(transport.get(), GST_WEBRTC_ICE_GATHERING_STATE_GATHERING);

    auto gatherResult = webkitGstWebRTCIceAgentGatherSocketAddresses(agent.get(), riceStreamId);
    if (typeOfService)
        webkitGstWebRTCIceAgentSetTypeOfService(agent.get(), riceStreamId, *typeOfService);

    Vector<GUniquePtr<RiceAddress>> riceAddresses;
    Vector<RiceTransportType> riceTransports;
    for (const auto& [addressString, protocol] : gatherResult.addresses.keys()) {
        GUniquePtr<RiceAddress> address(rice_address_new_from_string(addressString.ascii().data()));
        if (!address) [[unlikely]]
            continue;

        riceAddresses.append(WTF::move(address));
        riceTransports.append(fromRTCIceProtocol(protocol));
    }
    Vector<const RiceAddress*> riceAddressValues;
    for (const auto& addr : riceAddresses)
        riceAddressValues.append(addr.get());

    auto addressDataStorage = riceAddressValues.span();
    auto riceTransportStorage = riceTransports.span();

    // librice takes the TURN servers as pairs of a local socket and a configuration, and owns the configurations
    // given to it. Pair each configuration with every local TURN socket of its client transport.
    auto turnConfigs = webkitGstWebRTCIceAgentGetTurnConfigs(agent.get());
    Vector<GUniquePtr<RiceAddress>> turnAddresses;
    Vector<RiceTurnConfig*> turnConfigValues;
    for (const auto& config : turnConfigs) {
        auto clientTransport = rice_turn_config_get_client_transport(config.get());
        for (const auto& [addressString, protocol] : gatherResult.turnAddresses) {
            if (fromRTCIceProtocol(protocol) != clientTransport)
                continue;

            GUniquePtr<RiceAddress> address(rice_address_new_from_string(addressString.ascii().data()));
            if (!address) [[unlikely]]
                continue;

            turnAddresses.append(WTF::move(address));
            turnConfigValues.append(rice_turn_config_copy(config.get()));
        }
    }

    Vector<const RiceAddress*> turnAddressValues;
    for (const auto& addr : turnAddresses)
        turnAddressValues.append(addr.get());
    auto turnAddressDataStorage = turnAddressValues.span();
    auto turnConfigDataStorage = turnConfigValues.span();

    GRefPtr component = adoptGRef(rice_stream_get_component(riceStream.get(), 1));
    auto error = rice_component_gather_candidates(component.get(), riceAddressValues.size(), addressDataStorage.data(), riceTransportStorage.data(), turnAddressDataStorage.size(), turnAddressDataStorage.data(), turnConfigDataStorage.data());
    webkitGstWebRTCIceAgentWakeup(agent.get());
    return (error == RICE_ERROR_SUCCESS || error == RICE_ERROR_ALREADY_IN_PROGRESS);
}

bool webkitGstWebRTCIceStreamGatherCandidates(WebKitGstIceStream* stream)
{
    return webkitGstWebRTCIceStreamGatherCandidates(GST_WEBRTC_ICE_STREAM(stream));
}

void webkitGstWebRTCIceStreamHandleIncomingData(const WebKitGstIceStream* stream, unsigned riceStreamId, WebCore::RTCIceProtocol protocol, String&& from, String&& to, std::span<const uint8_t> data)
{
    GST_TRACE_OBJECT(stream, "Received %zu bytes", data.size());
    auto riceStream = findRiceStream(stream, riceStreamId);
    if (!riceStream) [[unlikely]]
        return;

    RiceTransportType transport = fromRTCIceProtocol(protocol);
    auto riceFrom = riceAddressFromString(from);
    auto riceTo = riceAddressFromString(to);
    auto now = WTF::MonotonicTime::now().secondsSinceEpoch();
    RiceStreamIncomingData result;

    {
        auto agent = stream->priv->agent.get();
        if (agent) [[likely]]
            webkitGstWebRTCIceAgentWakeup(agent.get());
    }

    // We do rtcp muxing into rtp, so the component ID is always 1.
    size_t componentId = 1;
    rice_stream_handle_incoming_data(riceStream.get(), componentId, transport, riceFrom.get(),
        riceTo.get(), data.data(), data.size(), now.nanoseconds(), &result);

    if (result.handled) {
        // May result in either the gather or conncheck sources making further progress.
        auto agent = stream->priv->agent.get();
        if (agent) [[likely]]
            webkitGstWebRTCIceAgentWakeup(agent.get());
    }

    if (result.data.size && result.data.ptr) {
        // Forward any non-STUN data to the pipeline for handling.
        if (auto transport = stream->priv->rtpTransport.get()) {
            GRefPtr buffer = adoptGRef(gst_buffer_new_memdup(result.data.ptr, result.data.size));
            webkitGstWebRTCIceTransportHandleIncomingData(WEBKIT_GST_WEBRTC_ICE_TRANSPORT(transport.get()), WTF::move(buffer));
        } else
            GST_WARNING_OBJECT(stream, "No RTP transport found for stream %u", riceStreamId);
    }

    if (!result.have_more_data)
        return;

    gsize dataSize;
    auto recvData = rice_stream_poll_recv(riceStream.get(), &componentId, &dataSize);
    while (recvData) {
        // librice numbers the components as ICE does, from 1 for RTP; GStreamer's enumeration starts at 0.
        auto component = componentId == 2 ? GST_WEBRTC_ICE_COMPONENT_RTCP : GST_WEBRTC_ICE_COMPONENT_RTP;
        GRefPtr transport = adoptGRef(webkitGstWebRTCIceStreamFindTransport(GST_WEBRTC_ICE_STREAM(stream), component));
        if (!transport) [[unlikely]] {
            rice_free_data(recvData);
            break;
        }

        GRefPtr buffer = adoptGRef(gst_buffer_new_wrapped_full(static_cast<GstMemoryFlags>(0), recvData, dataSize, 0, dataSize,
            recvData, reinterpret_cast<GDestroyNotify>(rice_free_data)));
        webkitGstWebRTCIceTransportHandleIncomingData(WEBKIT_GST_WEBRTC_ICE_TRANSPORT(transport.get()), WTF::move(buffer));

        recvData = rice_stream_poll_recv(riceStream.get(), &componentId, &dataSize);
        auto agent = stream->priv->agent.get();
        if (agent) [[likely]]
            webkitGstWebRTCIceAgentWakeup(agent.get());
    }
}

void webkitGstWebRTCIceStreamHandleAllocatedSocket(const WebKitGstIceStream* stream, unsigned riceStreamId, unsigned componentId, WebCore::RTCIceProtocol protocol, String&& from, String&& to, String&& socket)
{
    auto riceStream = findRiceStream(stream, riceStreamId);
    if (!riceStream) [[unlikely]]
        return;

    RiceTransportType transport = fromRTCIceProtocol(protocol);
    auto riceFrom = riceAddressFromString(from);
    auto riceTo = riceAddressFromString(to);
    // Without a socket address librice handles the allocation as failed.
    GUniquePtr<RiceAddress> riceSocket;
    if (!socket.isEmpty())
        riceSocket = riceAddressFromString(socket);
    auto now = WTF::MonotonicTime::now().secondsSinceEpoch();
    rice_stream_handle_allocated_socket(riceStream.get(), componentId, transport, riceFrom.get(), riceTo.get(), riceSocket.release(), now.nanoseconds());
}

GRefPtr<RiceStream> webkitGstWebRTCIceStreamGetRiceStream(WebKitGstIceStream* stream)
{
    Locker locker { stream->priv->generationsLock };
    return stream->priv->current.riceStream;
}

GRefPtr<RiceStream> webkitGstWebRTCIceStreamGetRiceStreamForRemoteCandidates(WebKitGstIceStream* stream)
{
    Locker locker { stream->priv->generationsLock };
    if (stream->priv->next && stream->priv->next->remoteCredentials.isSet())
        return stream->priv->next->riceStream;
    return stream->priv->current.riceStream;
}

static bool setCredentials(WebKitGstIceStream* stream, IceCredentials IceGeneration::* side, void (*setRiceCredentials)(RiceStream*, const RiceCredentials*), const char* ufrag, const char* pwd)
{
    auto priv = stream->priv;
    auto agent = priv->agent.get();
    if (!agent || !ufrag || !pwd)
        return false;

    IceCredentials credentials { CString { unsafeSpan(ufrag) }, CString { unsafeSpan(pwd) } };
    std::optional<unsigned> abandonedStreamId;
    {
        Locker locker { priv->generationsLock };
        auto* generation = &priv->current;
        if ((priv->current.*side).isSet()) {
            bool isCurrent = priv->current.*side == credentials;
            if (priv->next && ((*priv->next).*side).isSet()) {
                if ((*priv->next).*side == credentials)
                    return true;

                // Either the restart was given up, or it is restarted itself.
                abandonedStreamId = priv->next->riceStreamId;
                priv->next = std::nullopt;
            }

            if (!isCurrent) {
                if (!priv->next) {
                    auto riceStream = webkitGstWebRTCIceAgentCreateRiceStream(agent.get());
                    auto riceStreamId = static_cast<unsigned>(rice_stream_get_id(riceStream.get()));
                    GST_DEBUG_OBJECT(stream, "Restarting ICE with stream %u", riceStreamId);
                    priv->next = IceGeneration { riceStreamId, WTF::move(riceStream), { }, { }, false, false };
                }
                generation = &*priv->next;
            } else
                generation = nullptr;
        }

        if (generation) {
            GUniquePtr<RiceCredentials> riceCredentials(rice_credentials_new(credentials.ufrag.data(), credentials.pwd.data()));
            setRiceCredentials(generation->riceStream.get(), riceCredentials.get());
            generation->*side = WTF::move(credentials);
        }
    }

    if (abandonedStreamId)
        webkitGstWebRTCIceAgentFinalizeRiceStream(agent.get(), *abandonedStreamId);
    return true;
}

bool webkitGstWebRTCIceStreamSetLocalCredentials(WebKitGstIceStream* stream, const char* ufrag, const char* pwd)
{
    return setCredentials(stream, &IceGeneration::localCredentials, rice_stream_set_local_credentials, ufrag, pwd);
}

bool webkitGstWebRTCIceStreamSetRemoteCredentials(WebKitGstIceStream* stream, const char* ufrag, const char* pwd)
{
    return setCredentials(stream, &IceGeneration::remoteCredentials, rice_stream_set_remote_credentials, ufrag, pwd);
}

void webkitGstWebRTCIceStreamSetTypeOfService(WebKitGstIceStream* stream, unsigned typeOfService)
{
    {
        Locker locker { stream->priv->generationsLock };
        stream->priv->typeOfService = typeOfService;
    }

    auto agent = stream->priv->agent.get();
    if (!agent)
        return;
    for (auto riceStreamId : webkitGstWebRTCIceStreamGetRiceStreamIds(stream))
        webkitGstWebRTCIceAgentSetTypeOfService(agent.get(), riceStreamId, typeOfService);
}

bool webkitGstWebRTCIceStreamGetSelectedPair(WebKitGstIceStream* stream, GstWebRTCICECandidateStats** localStats, GstWebRTCICECandidateStats** remoteStats)
{
    auto transport = stream->priv->rtpTransport.get();
    if (!transport) [[unlikely]]
        return false;

    return webkitGstWebRTCIceTransportGetSelectedPair(WEBKIT_GST_WEBRTC_ICE_TRANSPORT(transport.get()), localStats, remoteStats);
}

static void webkit_gst_webrtc_ice_stream_class_init(WebKitGstIceStreamClass* klass)
{
    auto iceClass = GST_WEBRTC_ICE_STREAM_CLASS(klass);
    iceClass->find_transport = webkitGstWebRTCIceStreamFindTransport;
    iceClass->gather_candidates = webkitGstWebRTCIceStreamGatherCandidates;
}

WebKitGstIceStream* webkitGstWebRTCCreateIceStream(WebKitGstIceAgent* agent, GRefPtr<RiceStream>&& riceStream)
{
    unsigned streamId = rice_stream_get_id(riceStream.get());
    auto stream = reinterpret_cast<WebKitGstIceStream*>(g_object_new(WEBKIT_TYPE_GST_WEBRTC_ICE_STREAM, "stream-id", streamId, nullptr));

    gst_object_ref_sink(stream);

    stream->priv->agent.reset(agent);
    {
        Locker locker { stream->priv->generationsLock };
        stream->priv->current.riceStreamId = streamId;
        stream->priv->current.riceStream = WTF::move(riceStream);
    }
    return stream;
}

#undef GST_CAT_DEFAULT

#endif // USE(GSTREAMER_WEBRTC) && USE(LIBRICE)
