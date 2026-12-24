/*
 *  Copyright (C) 2021-2022 Igalia S.L. All rights reserved.
 *  Copyright (C) 2022 Metrological Group B.V.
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
#include "GStreamerIceTransportBackend.h"

#if ENABLE(WEB_RTC) && USE(GSTREAMER_WEBRTC)

#include "GStreamerWebRTCUtils.h"
#include "NotImplemented.h"
#include "RTCIceTcpCandidateType.h"
#include <JavaScriptCore/ArrayBuffer.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/glib/GMallocString.h>
#include <wtf/glib/GUniquePtr.h>

namespace WebCore {

GST_DEBUG_CATEGORY(webkit_webrtc_ice_transport_debug);
#define GST_CAT_DEFAULT webkit_webrtc_ice_transport_debug

WTF_MAKE_TZONE_ALLOCATED_IMPL(GStreamerIceTransportBackend);

GStreamerIceTransportBackend::GStreamerIceTransportBackend(GRefPtr<GstWebRTCDTLSTransport>&& transport)
    : m_backend(WTF::move(transport))
    , m_signalTarget(SignalTarget::create(*this))
{
    ASSERT(m_backend);

    static std::once_flag debugRegisteredFlag;
    std::call_once(debugRegisteredFlag, [] {
        GST_DEBUG_CATEGORY_INIT(webkit_webrtc_ice_transport_debug, "webkitwebrtcice", 0, "WebKit WebRTC ICE Transport");
    });

    m_signalTarget->withTarget([](auto& backend) {
        backend.iceTransportChanged();
    });
    m_signalTarget->connect(m_backend.get(), "notify::transport", G_CALLBACK(+[](GstWebRTCDTLSTransport*, GParamSpec*, SignalTarget* target) {
        target->withTarget([](auto& backend) {
            backend.iceTransportChanged();
        });
    }));
}

GStreamerIceTransportBackend::~GStreamerIceTransportBackend()
{
    m_signalTarget->clear();
    if (G_IS_OBJECT(m_iceTransport.get()))
        m_signalTarget->disconnect(m_iceTransport.get());
    m_signalTarget->disconnect(m_backend.get());
}

void GStreamerIceTransportBackend::iceTransportChanged()
{
    if (G_IS_OBJECT(m_iceTransport.get()))
        m_signalTarget->disconnect(m_iceTransport.get());

    g_object_get(m_backend.get(), "transport", &m_iceTransport.outPtr(), nullptr);

    // Setting same libnice socket size options as LibWebRTC. 1MB for incoming streams and 256Kb for outgoing streams.
    if (gstObjectHasProperty(GST_OBJECT_CAST(m_iceTransport.get()), "receive-buffer-size"_s))
        g_object_set(m_iceTransport.get(), "receive-buffer-size", 1048576, nullptr);

    if (gstObjectHasProperty(GST_OBJECT_CAST(m_iceTransport.get()), "send-buffer-size"_s))
        g_object_set(m_iceTransport.get(), "send-buffer-size", 262144, nullptr);

    m_signalTarget->connect(m_iceTransport.get(), "notify::state", G_CALLBACK(+[](GstWebRTCICETransport*, GParamSpec*, SignalTarget* target) {
        target->withTarget([](auto& backend) {
            backend.stateChanged();
        });
    }));
    m_signalTarget->connect(m_iceTransport.get(), "notify::gathering-state", G_CALLBACK(+[](GstWebRTCICETransport*, GParamSpec*, SignalTarget* target) {
        target->withTarget([](auto& backend) {
            backend.gatheringStateChanged();
        });
    }));
    // https://gitlab.freedesktop.org/gstreamer/gstreamer/-/merge_requests/8484
#if GST_CHECK_VERSION(1, 27, 0)
    m_signalTarget->connect(m_iceTransport.get(), "on-selected-candidate-pair-change", G_CALLBACK(+[](GstWebRTCICETransport* transport, SignalTarget* target) {
        // The agent of libnice can emit its queued signals in there.
        GUniquePtr<GstWebRTCICECandidatePair> selectedPair(gst_webrtc_ice_transport_get_selected_candidate_pair(transport));
        if (!selectedPair)
            return;
        target->withTarget([&](auto& backend) {
            backend.selectedCandidatePairChanged(*selectedPair);
        });
    }));
#endif
}

void GStreamerIceTransportBackend::registerClient(RTCIceTransportBackendClient& client)
{
    ASSERT(!m_client);
    m_client = client;

    m_signalTarget->withTarget([](auto& backend) {
        backend.notifyInitialState();
    });
}

void GStreamerIceTransportBackend::notifyInitialState()
{
    // Changes from here on come after the state that is posted here.
    m_isRegistered = true;

    GstWebRTCICEConnectionState transportState;
    GstWebRTCICEGatheringState gatheringState;
    g_object_get(m_iceTransport.get(), "state", &transportState, "gathering-state", &gatheringState, nullptr);

    callOnMainThread([target = m_signalTarget, transportState, gatheringState] {
        auto* backend = target->target();
        if (!backend || !backend->m_client)
            return;

#ifndef GST_DISABLE_GST_DEBUG
        auto desc = GMallocString::unsafeAdoptFromUTF8(g_enum_to_string(GST_TYPE_WEBRTC_ICE_CONNECTION_STATE, transportState));
        GST_DEBUG_OBJECT(backend->m_backend.get(), "Initial ICE transport state: %s", desc.utf8());
#endif

        // We start observing a bit late and might miss the checking state. Synthesize it as needed.
        if (transportState > GST_WEBRTC_ICE_CONNECTION_STATE_CHECKING && transportState != GST_WEBRTC_ICE_CONNECTION_STATE_CLOSED)
            backend->m_client->onStateChanged(RTCIceTransportState::Checking);

        backend->m_client->onStateChanged(toRTCIceTransportState(transportState));
        backend->m_client->onGatheringStateChanged(toRTCIceGatheringState(gatheringState));
    });
}

void GStreamerIceTransportBackend::unregisterClient()
{
    ASSERT(m_client);
    m_client.clear();
}

void GStreamerIceTransportBackend::stateChanged() const
{
    if (!m_isRegistered)
        return;

    GstWebRTCICEConnectionState transportState;
    g_object_get(m_iceTransport.get(), "state", &transportState, nullptr);

#ifndef GST_DISABLE_GST_DEBUG
    auto desc = GMallocString::unsafeAdoptFromUTF8(g_enum_to_string(GST_TYPE_WEBRTC_ICE_CONNECTION_STATE, transportState));
    GST_DEBUG_OBJECT(m_backend.get(), "ICE transport state changed to %s", desc.utf8());
#endif

    callOnMainThread([target = m_signalTarget, transportState] {
        auto* backend = target->target();
        if (!backend || !backend->m_client)
            return;
        backend->m_client->onStateChanged(toRTCIceTransportState(transportState));
    });
}

void GStreamerIceTransportBackend::gatheringStateChanged() const
{
    if (!m_isRegistered)
        return;

    GstWebRTCICEGatheringState gatheringState;
    g_object_get(m_iceTransport.get(), "gathering-state", &gatheringState, nullptr);
    callOnMainThread([target = m_signalTarget, gatheringState] {
        auto* backend = target->target();
        if (!backend || !backend->m_client)
            return;
        backend->m_client->onGatheringStateChanged(toRTCIceGatheringState(gatheringState));
    });
}

#if GST_CHECK_VERSION(1, 27, 0)
static Ref<RTCIceCandidate> candidateFromGstWebRTC(const GstWebRTCICECandidate* candidate)
{
    RTCIceCandidate::Fields fields;

    fields.component = toRTCIceComponent(candidate->component);

    if (candidate->stats) [[likely]] {
        fields.foundation = String::fromUTF8(GST_WEBRTC_ICE_CANDIDATE_STATS_FOUNDATION(candidate->stats));
        fields.priority = GST_WEBRTC_ICE_CANDIDATE_STATS_PRIORITY(candidate->stats);
        fields.address = String::fromUTF8(GST_WEBRTC_ICE_CANDIDATE_STATS_ADDRESS(candidate->stats));
        fields.protocol = toRTCIceProtocol(StringView::fromLatin1(GST_WEBRTC_ICE_CANDIDATE_STATS_PROTOCOL(candidate->stats)));
        fields.port = GST_WEBRTC_ICE_CANDIDATE_STATS_PORT(candidate->stats);

        fields.type = toRTCIceCandidateType(StringView::fromLatin1(GST_WEBRTC_ICE_CANDIDATE_STATS_TYPE(candidate->stats)));

        fields.usernameFragment = String::fromUTF8(GST_WEBRTC_ICE_CANDIDATE_STATS_USERNAME_FRAGMENT(candidate->stats));

        switch (GST_WEBRTC_ICE_CANDIDATE_STATS_TCP_TYPE(candidate->stats)) {
        case GST_WEBRTC_ICE_TCP_CANDIDATE_TYPE_ACTIVE:
            fields.tcpType = RTCIceTcpCandidateType::Active;
            break;
        case GST_WEBRTC_ICE_TCP_CANDIDATE_TYPE_PASSIVE:
            fields.tcpType = RTCIceTcpCandidateType::Passive;
            break;
        case GST_WEBRTC_ICE_TCP_CANDIDATE_TYPE_SO:
            fields.tcpType = RTCIceTcpCandidateType::So;
            break;
        case GST_WEBRTC_ICE_TCP_CANDIDATE_TYPE_NONE:
            break;
        };

        auto relatedAddress = CStringView::unsafeFromUTF8(GST_WEBRTC_ICE_CANDIDATE_STATS_RELATED_ADDRESS(candidate->stats));
        if (!relatedAddress.isNull()) {
            fields.relatedAddress = relatedAddress.span();
            fields.relatedPort = GST_WEBRTC_ICE_CANDIDATE_STATS_RELATED_PORT(candidate->stats);
        }
    }

    // FIXME: relayProtocol is not exposed in RTCIceCandidate::Fields.

    auto sdpMid = emptyString();
    auto candidateString = String::fromUTF8(candidate->candidate);
    return RTCIceCandidate::create(candidateString, sdpMid, WTF::move(fields));
}

void GStreamerIceTransportBackend::selectedCandidatePairChanged(const GstWebRTCICECandidatePair& selectedPair)
{
    auto localCandidate = candidateFromGstWebRTC(selectedPair.local);
    auto remoteCandidate = candidateFromGstWebRTC(selectedPair.remote);
    callOnMainThread([target = m_signalTarget, localCandidate = WTF::move(localCandidate), remoteCandidate = WTF::move(remoteCandidate)] mutable {
        auto* backend = target->target();
        if (!backend || !backend->m_client)
            return;
        backend->m_client->onSelectedCandidatePairChanged(WTF::move(localCandidate), WTF::move(remoteCandidate));
    });
}
#endif

#undef GST_CAT_DEFAULT

} // namespace WebCore

#endif // ENABLE(WEB_RTC) && USE(GSTREAMER_WEBRTC)
