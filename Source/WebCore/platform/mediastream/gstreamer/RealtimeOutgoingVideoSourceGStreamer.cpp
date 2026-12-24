/*
 *  Copyright (C) 2017-2022 Igalia S.L. All rights reserved.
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
#include "RealtimeOutgoingVideoSourceGStreamer.h"

#if USE(GSTREAMER_WEBRTC)
#include "ContextDestructionObserverInlines.h"
#include "GStreamerCommon.h"
#include "GStreamerMediaStreamSource.h"
#include "GStreamerRegistryScanner.h"
#include "GStreamerVideoRTPPacketizer.h"
#include "MediaStreamTrack.h"
#include <wtf/text/MakeString.h>

GST_DEBUG_CATEGORY(webkit_webrtc_outgoing_video_debug);
#define GST_CAT_DEFAULT webkit_webrtc_outgoing_video_debug

namespace WebCore {

RealtimeOutgoingVideoSourceGStreamer::RealtimeOutgoingVideoSourceGStreamer(const RefPtr<UniqueSSRCGenerator>& ssrcGenerator, const String& mediaStreamId, MediaStreamTrack& track)
    : RealtimeOutgoingMediaSourceGStreamer(RealtimeOutgoingMediaSourceGStreamer::Type::Video, ssrcGenerator, mediaStreamId, track)
{
    initialize();
}

RealtimeOutgoingVideoSourceGStreamer::RealtimeOutgoingVideoSourceGStreamer(const RefPtr<UniqueSSRCGenerator>& ssrcGenerator)
    : RealtimeOutgoingMediaSourceGStreamer(RealtimeOutgoingMediaSourceGStreamer::Type::Video, ssrcGenerator)
{
    initialize();
}

RealtimeOutgoingVideoSourceGStreamer::~RealtimeOutgoingVideoSourceGStreamer() = default;

void RealtimeOutgoingVideoSourceGStreamer::initialize()
{
    static std::once_flag debugRegisteredFlag;
    std::call_once(debugRegisteredFlag, [] {
        GST_DEBUG_CATEGORY_INIT(webkit_webrtc_outgoing_video_debug, "webkitwebrtcoutgoingvideo", 0, "WebKit WebRTC outgoing video");
    });
    registerWebKitGStreamerElements();

    static Atomic<uint64_t> sourceCounter = 0;
    gst_element_set_name(m_bin.get(), makeString("outgoing-video-source-"_s, sourceCounter.exchangeAdd(1)).ascii().data());

    // The fallback is only for senders without track. Next to a track it would run for the whole call, with all its buffers dropped.
    if (m_outgoingSource)
        return;

    m_fallbackSource = gst_element_factory_make("videotestsrc", nullptr);
    gst_util_set_object_arg(G_OBJECT(m_fallbackSource.get()), "pattern", "black");
    g_object_set(m_fallbackSource.get(), "is-live", TRUE, "do-timestamp", TRUE, nullptr);
    gst_bin_add(GST_BIN_CAST(m_bin.get()), m_fallbackSource.get());
    gst_element_link(m_fallbackSource.get(), m_inputSelector.get());
}

RTCRtpCapabilities RealtimeOutgoingVideoSourceGStreamer::rtpCapabilities() const
{
    auto& registryScanner = GStreamerRegistryScanner::singleton();
    return registryScanner.videoRtpCapabilities(GStreamerRegistryScanner::Configuration::Encoding);
}

GRefPtr<GstPad> RealtimeOutgoingVideoSourceGStreamer::outgoingSourcePad() const
{
    if (WEBKIT_IS_MEDIA_STREAM_SRC(m_outgoingSource.get()))
        return adoptGRef(gst_element_get_static_pad(m_outgoingSource.get(), "video_src0"));
    return adoptGRef(gst_element_get_static_pad(m_fallbackSource.get(), "src"));
}

RefPtr<GStreamerRTPPacketizer> RealtimeOutgoingVideoSourceGStreamer::createPacketizer(RefPtr<UniqueSSRCGenerator> ssrcGenerator, const GstStructure* codecParameters, GUniquePtr<GstStructure>&& encodingParameters)
{
    return GStreamerVideoRTPPacketizer::create(ssrcGenerator, codecParameters, WTF::move(encodingParameters));
}

GRefPtr<GstCaps> RealtimeOutgoingVideoSourceGStreamer::codecsInSendingOrder(GRefPtr<GstCaps>&& codecPreferences) const
{
    // The remote takes any of the negotiated codecs (RFC 3264, section 5.1) and should get the first it listed (section
    // 6.1). That one may be encoded in software here while another has a hardware encoder, as a constrained baseline
    // H.264 next to a high profile one or to VP9 can: the codecs with a hardware encoder are tried first, each group in
    // the remote's order.
    auto& registryScanner = GStreamerRegistryScanner::singleton();
    auto hardwareCodecs = adoptGRef(gst_caps_new_empty());
    auto otherCodecs = adoptGRef(gst_caps_new_empty());
    unsigned totalCodecs = gst_caps_get_size(codecPreferences.get());
    for (unsigned i = 0; i < totalCodecs; i++) {
        const auto* codecParameters = gst_caps_get_structure(codecPreferences.get(), i);
        auto codec = GStreamerVideoRTPPacketizer::codecForRTPParameters(codecParameters);
        bool hasHardwareEncoder = !codec.isEmpty() && registryScanner.isCodecSupported(GStreamerRegistryScanner::Configuration::Encoding, codec, true);
        gst_caps_append_structure(hasHardwareEncoder ? hardwareCodecs.get() : otherCodecs.get(), gst_structure_copy(codecParameters));
    }

    if (gst_caps_is_empty(hardwareCodecs.get()) || gst_caps_is_empty(otherCodecs.get()))
        return WTF::move(codecPreferences);

    gst_caps_append(hardwareCodecs.get(), otherCodecs.leakRef());
    GST_DEBUG_OBJECT(m_bin.get(), "Codecs in sending order: %" GST_PTR_FORMAT, hardwareCodecs.get());
    return hardwareCodecs;
}

void RealtimeOutgoingVideoSourceGStreamer::dispatchBitrateRequest(uint32_t bitrate)
{
    if (m_parameters) {
        auto encodings = gstStructureGetList<const GstStructure*>(m_parameters.get(), "encodings"_s);
        if (encodings.size() == 1) {
            if (auto maxBitrate = gstStructureGet<unsigned>(encodings.first(), "max-bitrate"_s); maxBitrate && *maxBitrate >= 1000)
                bitrate = std::min(bitrate, *maxBitrate);
        }
    }
    gst_element_send_event(m_bin.get(), gst_event_new_custom(GST_EVENT_CUSTOM_DOWNSTREAM_OOB, gst_structure_new("encoder-bitrate-change-request", "bitrate", G_TYPE_UINT, static_cast<uint32_t>(bitrate / 1000), nullptr)));
}

#undef GST_CAT_DEFAULT

} // namespace WebCore

#endif // USE(GSTREAMER_WEBRTC)
