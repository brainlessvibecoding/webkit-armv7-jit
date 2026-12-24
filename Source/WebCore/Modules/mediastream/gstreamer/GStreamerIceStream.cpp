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

// The ICE of one pair of credentials. A restart starts another one.
struct IceGeneration {
    unsigned riceStreamId { 0 };
    GRefPtr<RiceStream> riceStream;
    IceCredentials localCredentials;
    IceCredentials remoteCredentials;
    Vector<CString> remoteCandidates;
    bool gatheringStarted { false };
    bool gatheringDone { false };
    bool isConnected { false };
    bool hasFailed { false };
    bool isTcpCongested { false };

    // Only one side has given its credentials yet.
    bool isProposed() const { return localCredentials.isSet() != remoteCredentials.isSet(); }
    bool isNegotiated() const { return localCredentials.isSet() && remoteCredentials.isSet(); }
};

typedef struct _WebKitGstIceStreamPrivate {
    GThreadSafeWeakPtr<WebKitGstIceAgent> agent;

    // From the oldest to the latest. The media stays on the current one until a later one has selected a pair. The ones
    // before it receive what the peer sent before it switched as well, and keep the sockets of their TURN allocations.
    Lock generationsLock;
    Vector<IceGeneration> generations WTF_GUARDED_BY_LOCK(generationsLock);
    size_t currentGeneration WTF_GUARDED_BY_LOCK(generationsLock) { 0 };
    std::optional<unsigned> typeOfService WTF_GUARDED_BY_LOCK(generationsLock);
    GstWebRTCICEGatheringState gatheringState WTF_GUARDED_BY_LOCK(generationsLock) { GST_WEBRTC_ICE_GATHERING_STATE_NEW };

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
    Locker locker { stream->priv->generationsLock };
    for (auto& generation : stream->priv->generations) {
        if (generation.riceStreamId == riceStreamId)
            return generation.riceStream;
    }
    return nullptr;
}

bool webkitGstWebRTCIceStreamHasRiceStream(const WebKitGstIceStream* stream, unsigned riceStreamId)
{
    return findRiceStream(stream, riceStreamId);
}

bool webkitGstWebRTCIceStreamIsInLocalDescription(const WebKitGstIceStream* stream, unsigned riceStreamId)
{
    Locker locker { stream->priv->generationsLock };
    auto index = stream->priv->generations.reverseFindIf([](auto& generation) {
        return generation.localCredentials.isSet();
    });
    return index != notFound && stream->priv->generations[index].riceStreamId == riceStreamId;
}

Vector<unsigned> webkitGstWebRTCIceStreamGetRiceStreamIds(const WebKitGstIceStream* stream)
{
    Locker locker { stream->priv->generationsLock };
    return WTF::map(stream->priv->generations, [](auto& generation) {
        return generation.riceStreamId;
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

// The gathering state is the one of the latest generation that has started to gather.
static void updateGatheringState(WebKitGstIceStreamPrivate* priv)
{
    auto state = GST_WEBRTC_ICE_GATHERING_STATE_NEW;
    {
        Locker locker { priv->generationsLock };
        auto index = priv->generations.reverseFindIf([](auto& generation) {
            return generation.gatheringStarted;
        });
        if (index != notFound)
            state = priv->generations[index].gatheringDone ? GST_WEBRTC_ICE_GATHERING_STATE_COMPLETE : GST_WEBRTC_ICE_GATHERING_STATE_GATHERING;
        if (state == priv->gatheringState)
            return;
        priv->gatheringState = state;
    }

    if (auto transport = priv->rtpTransport.get())
        gst_webrtc_ice_transport_gathering_state_change(GST_WEBRTC_ICE_TRANSPORT(transport.get()), state);
    if (auto transport = priv->rtcpTransport.get())
        gst_webrtc_ice_transport_gathering_state_change(GST_WEBRTC_ICE_TRANSPORT(transport.get()), state);
}

void webkitGstWebRTCIceStreamGatheringDone(const WebKitGstIceStream* ice, unsigned riceStreamId)
{
    {
        Locker locker { ice->priv->generationsLock };
        for (auto& generation : ice->priv->generations) {
            if (generation.riceStreamId == riceStreamId)
                generation.gatheringDone = true;
        }
    }
    updateGatheringState(ice->priv);
}

void webkitGstWebRTCIceStreamAddLocalGatheredCandidate(const WebKitGstIceStream* ice, unsigned riceStreamId, const RiceGatheredCandidate& candidate)
{
    GST_DEBUG_OBJECT(ice, "Local candidate gathered for stream %u on component %zu", riceStreamId, candidate.candidate.component_id);
    if (auto riceStream = findRiceStream(ice, riceStreamId))
        rice_stream_add_local_gathered_candidate(riceStream.get(), &candidate);
}

void webkitGstWebRTCIceStreamNewSelectedPair(const WebKitGstIceStream* ice, unsigned riceStreamId, const RiceAgentSelectedPair& pair)
{
    // Each one kept has its sockets and maybe a TURN allocation.
    static constexpr size_t maximumPreviousGenerations = 4;

    auto priv = ice->priv;
    bool isRestarted = false;
    Vector<unsigned> oldStreamIds;
    {
        Locker locker { priv->generationsLock };
        auto index = priv->generations.findIf([&](auto& generation) {
            return generation.riceStreamId == riceStreamId;
        });
        if (index == notFound || index < priv->currentGeneration)
            return;

        if (index > priv->currentGeneration) {
            GST_DEBUG_OBJECT(ice, "ICE restarted, stream %u replaces %u", riceStreamId, priv->generations[priv->currentGeneration].riceStreamId);
            isRestarted = true;
            priv->currentGeneration = index;
            priv->generations[index].isConnected = true;
            while (priv->currentGeneration > maximumPreviousGenerations) {
                oldStreamIds.append(priv->generations[0].riceStreamId);
                priv->generations.removeAt(0);
                priv->currentGeneration--;
            }
        }
    }

    if (auto transport = priv->rtpTransport.get()) {
        webkitGstWebRTCIceTransportNewSelectedPair(WEBKIT_GST_WEBRTC_ICE_TRANSPORT(transport.get()), pair);
        if (isRestarted)
            gst_webrtc_ice_transport_connection_state_change(transport.get(), GST_WEBRTC_ICE_CONNECTION_STATE_CONNECTED);
    }

    auto agent = priv->agent.get();
    if (!agent)
        return;
    for (auto oldStreamId : oldStreamIds)
        webkitGstWebRTCIceAgentFinalizeRiceStream(agent.get(), oldStreamId);
}

// During an ICE restart the state of the transport is the one of the generation that carries the media as long as it is
// connected.
static bool shouldReportComponentState(WebKitGstIceStreamPrivate* priv, unsigned riceStreamId, RiceComponentConnectionState& state)
{
    Locker locker { priv->generationsLock };
    auto index = priv->generations.findIf([&](auto& generation) {
        return generation.riceStreamId == riceStreamId;
    });
    if (index == notFound || index < priv->currentGeneration)
        return false;

    bool isLast = index == priv->generations.size() - 1;
    auto& current = priv->generations[priv->currentGeneration];
    priv->generations[index].hasFailed = state == RICE_COMPONENT_CONNECTION_STATE_FAILED;
    if (index > priv->currentGeneration) {
        // Its selected pair reports that it is connected.
        if (state == RICE_COMPONENT_CONNECTION_STATE_CONNECTED || current.isConnected)
            return false;
        return state != RICE_COMPONENT_CONNECTION_STATE_FAILED || isLast;
    }

    current.isConnected = state == RICE_COMPONENT_CONNECTION_STATE_CONNECTED;
    if (state == RICE_COMPONENT_CONNECTION_STATE_FAILED && !isLast && priv->generations.last().isNegotiated() && !priv->generations.last().hasFailed)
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
        auto& generation = stream->priv->generations.last();
        if (generation.gatheringStarted) {
            GST_DEBUG_OBJECT(ice, "Candidates were already gathered");
            return TRUE;
        }

        // The peer restarts ICE, our credentials come with the answer.
        if (stream->priv->generations.size() > 1 && !generation.localCredentials.isSet())
            return TRUE;

        generation.gatheringStarted = true;
        riceStreamId = generation.riceStreamId;
        riceStream = generation.riceStream;
        typeOfService = stream->priv->typeOfService;
    }
    updateGatheringState(stream->priv);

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

void webkitGstWebRTCIceStreamHandleTcpClosed(const WebKitGstIceStream* stream, unsigned riceStreamId, String&& from, String&& to)
{
    GST_DEBUG_OBJECT(stream, "TCP connection from %s to %s was closed", from.utf8().data(), to.utf8().data());
    auto riceStream = findRiceStream(stream, riceStreamId);
    if (!riceStream) [[unlikely]]
        return;

    auto riceFrom = riceAddressFromString(from);
    auto riceTo = riceAddressFromString(to);
    if (!riceFrom || !riceTo) [[unlikely]]
        return;
    auto now = WTF::MonotonicTime::now().secondsSinceEpoch();
    rice_stream_handle_tcp_closed(riceStream.get(), riceFrom.get(), riceTo.get(), now.nanoseconds());
}

void webkitGstWebRTCIceStreamSetTcpCongested(const WebKitGstIceStream* stream, unsigned riceStreamId, bool isCongested)
{
    GST_DEBUG_OBJECT(stream, "TCP connection of stream %u is %scongested", riceStreamId, isCongested ? "" : "not ");
    Locker locker { stream->priv->generationsLock };
    for (auto& generation : stream->priv->generations) {
        if (generation.riceStreamId == riceStreamId)
            generation.isTcpCongested = isCongested;
    }
}

bool webkitGstWebRTCIceStreamIsTcpCongested(const WebKitGstIceStream* stream)
{
    Locker locker { stream->priv->generationsLock };
    return stream->priv->generations[stream->priv->currentGeneration].isTcpCongested;
}

GRefPtr<RiceStream> webkitGstWebRTCIceStreamGetRiceStream(WebKitGstIceStream* stream)
{
    Locker locker { stream->priv->generationsLock };
    return stream->priv->generations[stream->priv->currentGeneration].riceStream;
}

static IceGeneration& generationForRemoteCandidates(WebKitGstIceStreamPrivate* priv, std::optional<unsigned> riceStreamId = std::nullopt) WTF_REQUIRES_LOCK(priv->generationsLock)
{
    if (riceStreamId) {
        auto index = priv->generations.findIf([&](auto& generation) {
            return generation.riceStreamId == *riceStreamId;
        });
        if (index != notFound)
            return priv->generations[index];
    }

    auto index = priv->generations.reverseFindIf([](auto& generation) {
        return generation.remoteCredentials.isSet();
    });
    return index == notFound ? priv->generations.last() : priv->generations[index];
}

static void addRemoteCandidate(RiceStream* riceStream, const CString& sdp)
{
    if (GUniquePtr<RiceCandidate> candidate { rice_candidate_new_from_sdp_string(sdp.data()) })
        rice_stream_add_remote_candidate(riceStream, candidate.get());
}

unsigned webkitGstWebRTCIceStreamGetRiceStreamIdForRemoteCandidates(WebKitGstIceStream* stream)
{
    Locker locker { stream->priv->generationsLock };
    return generationForRemoteCandidates(stream->priv).riceStreamId;
}

bool webkitGstWebRTCIceStreamAddRemoteCandidate(WebKitGstIceStream* stream, const char* sdp, std::optional<unsigned> riceStreamId)
{
    GUniquePtr<RiceCandidate> candidate(rice_candidate_new_from_sdp_string(sdp));
    if (!candidate)
        return false;

    Locker locker { stream->priv->generationsLock };
    auto& generation = generationForRemoteCandidates(stream->priv, riceStreamId);
    generation.remoteCandidates.appendIfNotContains(CString { unsafeSpan(sdp) });
    rice_stream_add_remote_candidate(generation.riceStream.get(), candidate.get());
    return true;
}

void webkitGstWebRTCIceStreamEndOfRemoteCandidates(WebKitGstIceStream* stream)
{
    Locker locker { stream->priv->generationsLock };
    rice_stream_end_of_remote_candidates(generationForRemoteCandidates(stream->priv).riceStream.get());
}

static IceGeneration createGeneration(WebKitGstIceAgent* agent)
{
    IceGeneration generation;
    generation.riceStream = webkitGstWebRTCIceAgentCreateRiceStream(agent);
    generation.riceStreamId = static_cast<unsigned>(rice_stream_get_id(generation.riceStream.get()));
    return generation;
}

// webrtcbin sets the credentials of each side with its description, those of both with an answer, and those of the
// current descriptions again when an offer is rolled back.
static bool setCredentials(WebKitGstIceStream* stream, IceCredentials IceGeneration::* side, void (*setRiceCredentials)(RiceStream*, const RiceCredentials*), const char* ufrag, const char* pwd)
{
    auto priv = stream->priv;
    auto agent = priv->agent.get();
    if (!agent || !ufrag || !pwd)
        return false;

    IceCredentials credentials { CString { unsafeSpan(ufrag) }, CString { unsafeSpan(pwd) } };
    Vector<unsigned> abandonedStreamIds;
    {
        Locker locker { priv->generationsLock };
        auto& generations = priv->generations;
        bool isSet = generations.last().*side == credentials;

        // This side offered to restart, and now it does not or it does with other credentials.
        if (!isSet && (generations.last().*side).isSet() && generations.last().isProposed() && generations.size() > 1) {
            abandonedStreamIds.append(generations.last().riceStreamId);
            generations.removeLast();
            isSet = generations.last().*side == credentials;
        }

        if (!isSet) {
            if (generations.last().isNegotiated()) {
                generations.append(createGeneration(agent.get()));
                GST_DEBUG_OBJECT(stream, "Restarting ICE with stream %u", generations.last().riceStreamId);

                // Of those that have not connected yet, only the one before is of use, when this one is rolled back.
                while (generations.size() > priv->currentGeneration + 3) {
                    abandonedStreamIds.append(generations[priv->currentGeneration + 1].riceStreamId);
                    generations.removeAt(priv->currentGeneration + 1);
                }
            } else if (side == &IceGeneration::localCredentials && generations.last().gatheringStarted) {
                // Candidates gathered without these credentials were not given to the peer: gather again.
                auto generation = createGeneration(agent.get());
                generation.remoteCredentials = generations.last().remoteCredentials;
                generation.remoteCandidates = generations.last().remoteCandidates;
                if (generation.remoteCredentials.isSet()) {
                    GUniquePtr<RiceCredentials> riceCredentials(rice_credentials_new(generation.remoteCredentials.ufrag.data(), generation.remoteCredentials.pwd.data()));
                    rice_stream_set_remote_credentials(generation.riceStream.get(), riceCredentials.get());
                }
                for (auto& candidate : generation.remoteCandidates)
                    addRemoteCandidate(generation.riceStream.get(), candidate);
                abandonedStreamIds.append(generations.last().riceStreamId);
                generations.last() = WTF::move(generation);
            }

            auto& generation = generations.last();
            GUniquePtr<RiceCredentials> riceCredentials(rice_credentials_new(credentials.ufrag.data(), credentials.pwd.data()));
            setRiceCredentials(generation.riceStream.get(), riceCredentials.get());
            generation.*side = WTF::move(credentials);

            // The peer answered our restart without one of its own, so its candidates stay the same.
            if (generations.size() > 1 && generation.isNegotiated()) {
                auto& previous = generations[generations.size() - 2];
                if (previous.remoteCredentials == generation.remoteCredentials) {
                    generation.remoteCandidates = previous.remoteCandidates;
                    for (auto& candidate : generation.remoteCandidates)
                        addRemoteCandidate(generation.riceStream.get(), candidate);
                }
            }
        }
    }

    for (auto abandonedStreamId : abandonedStreamIds)
        webkitGstWebRTCIceAgentFinalizeRiceStream(agent.get(), abandonedStreamId);
    if (!abandonedStreamIds.isEmpty())
        updateGatheringState(priv);
    return true;
}

void webkitGstWebRTCIceStreamReset(WebKitGstIceStream* stream)
{
    auto priv = stream->priv;
    auto agent = priv->agent.get();
    if (!agent)
        return;

    Vector<unsigned> riceStreamIds = webkitGstWebRTCIceStreamGetRiceStreamIds(stream);
    {
        Locker locker { priv->generationsLock };
        priv->generations.clear();
        priv->generations.append(createGeneration(agent.get()));
        priv->currentGeneration = 0;
    }
    for (auto riceStreamId : riceStreamIds)
        webkitGstWebRTCIceAgentFinalizeRiceStream(agent.get(), riceStreamId);
    updateGatheringState(priv);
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
        IceGeneration generation;
        generation.riceStreamId = streamId;
        generation.riceStream = WTF::move(riceStream);
        Locker locker { stream->priv->generationsLock };
        stream->priv->generations.append(WTF::move(generation));
    }
    return stream;
}

#undef GST_CAT_DEFAULT

#endif // USE(GSTREAMER_WEBRTC) && USE(LIBRICE)
