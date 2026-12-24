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

#if USE(GSTREAMER_WEBRTC) && USE(LIBRICE)

#include "GStreamerIceAgent.h"
#include "GStreamerIceTransport.h"
#include "GUniquePtrRice.h"
#include "RTCIceComponent.h"
#include "RTCIceConnectionState.h"
#include "RTCIceProtocol.h"
#include <glib-object.h>
#include <wtf/Forward.h>

typedef struct _WebKitGstIceStream WebKitGstIceStream;
typedef struct _WebKitGstIceStreamClass WebKitGstIceStreamClass;

#define WEBKIT_TYPE_GST_WEBRTC_ICE_STREAM (webkit_gst_webrtc_ice_stream_get_type())
#define WEBKIT_GST_WEBRTC_ICE_STREAM(obj) (G_TYPE_CHECK_INSTANCE_CAST((obj), WEBKIT_TYPE_GST_WEBRTC_ICE_STREAM, WebKitGstIceStream))
#define WEBKIT_GST_WEBRTC_ICE_STREAM_CLASS(klass) (G_TYPE_CHECK_CLASS_CAST((klass), WEBKIT_TYPE_GST_WEBRTC_ICE_STREAM, WebKitGstIceStreamClass))
#define WEBKIT_IS_GST_WEBRTC_ICE_STREAM(obj) (G_TYPE_CHECK_INSTANCE_TYPE((obj), WEBKIT_TYPE_GST_WEBRTC_ICE_STREAM))
#define WEBKIT_IS_GST_WEBRTC_ICE_STREAM_CLASS(klass) (G_TYPE_CHECK_CLASS_TYPE((klass), WEBKIT_TYPE_GST_WEBRTC_ICE_STREAM))

GType webkit_gst_webrtc_ice_stream_get_type();

WebKitGstIceStream* webkitGstWebRTCCreateIceStream(WebKitGstIceAgent*, GRefPtr<RiceStream>&&);

GstWebRTCICETransport* webkitGstWebRTCIceStreamFindTransport(GstWebRTCICEStream*, GstWebRTCICEComponent);

// An ICE restart gives the stream another librice stream, with its own ID, credentials, candidates and sockets.
bool webkitGstWebRTCIceStreamHasRiceStream(const WebKitGstIceStream*, unsigned riceStreamId);
// Its candidates are for the peer.
bool webkitGstWebRTCIceStreamIsInLocalDescription(const WebKitGstIceStream*, unsigned riceStreamId);
Vector<unsigned> webkitGstWebRTCIceStreamGetRiceStreamIds(const WebKitGstIceStream*);
// The first offer was rolled back, nothing is negotiated.
void webkitGstWebRTCIceStreamReset(WebKitGstIceStream*);

void webkitGstWebRTCIceStreamHandleIncomingData(const WebKitGstIceStream*, unsigned riceStreamId, WebCore::RTCIceProtocol, String&&, String&&, std::span<const uint8_t>);
void webkitGstWebRTCIceStreamHandleAllocatedSocket(const WebKitGstIceStream*, unsigned riceStreamId, unsigned componentId, WebCore::RTCIceProtocol, String&&, String&&, String&&);
void webkitGstWebRTCIceStreamHandleTcpClosed(const WebKitGstIceStream*, unsigned riceStreamId, String&&, String&&);

void webkitGstWebRTCIceStreamSetTcpCongested(const WebKitGstIceStream*, unsigned riceStreamId, bool);

// Whether the network takes the media slower than it is sent.
bool webkitGstWebRTCIceStreamIsTcpCongested(const WebKitGstIceStream*);

// The one that carries the media.
GRefPtr<RiceStream> webkitGstWebRTCIceStreamGetRiceStream(WebKitGstIceStream*);
// They go to the latest credentials of the peer, unless the ID names the ones they came for.
unsigned webkitGstWebRTCIceStreamGetRiceStreamIdForRemoteCandidates(WebKitGstIceStream*);
bool webkitGstWebRTCIceStreamAddRemoteCandidate(WebKitGstIceStream*, const char* sdp, std::optional<unsigned> riceStreamId = std::nullopt);
void webkitGstWebRTCIceStreamEndOfRemoteCandidates(WebKitGstIceStream*);
bool webkitGstWebRTCIceStreamSetLocalCredentials(WebKitGstIceStream*, const char* ufrag, const char* pwd);
bool webkitGstWebRTCIceStreamSetRemoteCredentials(WebKitGstIceStream*, const char* ufrag, const char* pwd);
void webkitGstWebRTCIceStreamSetTypeOfService(WebKitGstIceStream*, unsigned);
bool webkitGstWebRTCIceStreamGatherCandidates(WebKitGstIceStream*);
void webkitGstWebRTCIceStreamGatheringDone(const WebKitGstIceStream*, unsigned riceStreamId);


void webkitGstWebRTCIceStreamAddLocalGatheredCandidate(const WebKitGstIceStream*, unsigned riceStreamId, const RiceGatheredCandidate&);
void webkitGstWebRTCIceStreamNewSelectedPair(const WebKitGstIceStream*, unsigned riceStreamId, const RiceAgentSelectedPair&);
void webkitGstWebRTCIceStreamComponentStateChanged(const WebKitGstIceStream*, unsigned riceStreamId, const RiceAgentComponentStateChange&);
bool webkitGstWebRTCIceStreamGetSelectedPair(WebKitGstIceStream*, GstWebRTCICECandidateStats**, GstWebRTCICECandidateStats**);

#endif // USE(GSTREAMER_WEBRTC) && USE(LIBRICE)
