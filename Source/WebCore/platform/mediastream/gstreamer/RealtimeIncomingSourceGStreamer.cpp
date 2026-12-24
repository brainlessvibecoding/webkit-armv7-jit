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

#if USE(GSTREAMER_WEBRTC)
#include "RealtimeIncomingSourceGStreamer.h"

#include "GStreamerCommon.h"
#include "NotImplemented.h"
#include <gst/app/gstappsink.h>
#include <wtf/MainThread.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/WTFString.h>

GST_DEBUG_CATEGORY(webkit_webrtc_incoming_media_debug);
#define GST_CAT_DEFAULT webkit_webrtc_incoming_media_debug

namespace WebCore {

RealtimeIncomingSourceGStreamer::RealtimeIncomingSourceGStreamer(const CaptureDevice& device)
    : RealtimeMediaSource(device)
{
    static std::once_flag debugRegisteredFlag;
    std::call_once(debugRegisteredFlag, [] {
        GST_DEBUG_CATEGORY_INIT(webkit_webrtc_incoming_media_debug, "webkitwebrtcincoming", 0, "WebKit WebRTC incoming media");
    });
}

// Takes the bin of a stream, with its parser and decoder, away from the source pad of webrtcbin.
static void removeStreamBin(GRefPtr<GstElement>&& bin)
{
    auto sinkPad = adoptGRef(gst_element_get_static_pad(bin.get(), "sink"));
    auto webrtcSrcPad = adoptGRef(gst_pad_get_peer(sinkPad.get()));
    if (!webrtcSrcPad)
        return;

    gst_pad_add_probe(webrtcSrcPad.get(), GST_PAD_PROBE_TYPE_IDLE, [](GstPad* pad, GstPadProbeInfo*, gpointer userData) -> GstPadProbeReturn {
        // A late packet must not fail, webrtcbin would stop receiving for all the medias of the bundle.
        gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_DATA_DOWNSTREAM, [](GstPad*, GstPadProbeInfo*, gpointer) -> GstPadProbeReturn {
            return GST_PAD_PROBE_DROP;
        }, nullptr, nullptr);

        auto bin = GST_ELEMENT_CAST(userData);
        auto sinkPad = adoptGRef(gst_element_get_static_pad(bin, "sink"));
        gst_pad_unlink(pad, sinkPad.get());
        gst_element_call_async(bin, [](GstElement* bin, gpointer) {
            // It stays locked, the pipeline must not start it again before it is removed.
            gst_element_set_locked_state(bin, TRUE);
            gst_element_set_state(bin, GST_STATE_NULL);
            // This might be the last reference of the pipeline, which goes on the main thread.
            callOnMainThread([bin = GRefPtr(bin)] {
                if (auto pipeline = adoptGRef(gst_element_get_parent(bin.get())))
                    gst_bin_remove(GST_BIN_CAST(pipeline.get()), bin.get());
            });
        }, nullptr, nullptr);
        return GST_PAD_PROBE_REMOVE;
    }, bin.leakRef(), gst_object_unref);
}

bool RealtimeIncomingSourceGStreamer::setBin(GRefPtr<GstElement>&& bin)
{
    if (m_bin == bin)
        return false;

    // The peer started another stream for the same track, with its own SSRC and webrtcbin pad.
    if (m_bin) {
        GST_DEBUG_OBJECT(m_bin.get(), "Replaced by %" GST_PTR_FORMAT, bin.get());
        auto previousBin = m_bin;
        tearDown();
        removeStreamBin(WTF::move(previousBin));
    }

    m_bin = WTF::move(bin);
    {
        Locker locker { m_sinkLock };
        m_sink = adoptGRef(gst_bin_get_by_name(GST_BIN_CAST(m_bin.get()), "sink"));
    }
    g_object_set(m_sink.get(), "signal-handoffs", TRUE, nullptr);

    auto handoffCallback = G_CALLBACK(+[](GstElement*, GstBuffer* buffer, GstPad* pad, gpointer userData) {
        RefPtr source = static_cast<ThreadSafeWeakPtr<RealtimeIncomingSourceGStreamer>*>(userData)->get();
        if (!source)
            return;

        auto caps = adoptGRef(gst_pad_get_current_caps(pad));
        auto sample = adoptGRef(gst_sample_new(buffer, caps.get(), nullptr, nullptr));
        // The sound must not wait for a busy main thread, nothing of an audio source depends on it.
        if (source->isIncomingAudioSource()) {
            source->dispatchSample(WTF::move(sample));
            return;
        }

        // dispatchSample might trigger RealtimeMediaSource::notifySettingsDidChangeObservers()
        // which expects to run in the main thread.
        callOnMainThread([weakSource = ThreadSafeWeakPtr { *source }, sample = WTF::move(sample)]() mutable {
            if (RefPtr source = weakSource.get())
                source->dispatchSample(WTF::move(sample));
        });
    });
    // Neither disconnecting a handler nor removing a probe waits for a running one, so they have no plain pointer to
    // this source.
    auto connectHandoff = [&](const char* signalName) {
        return g_signal_connect_data(m_sink.get(), signalName, handoffCallback, new ThreadSafeWeakPtr<RealtimeIncomingSourceGStreamer> { *this }, reinterpret_cast<GClosureNotify>(+[](gpointer data, GClosure*) {
            delete static_cast<ThreadSafeWeakPtr<RealtimeIncomingSourceGStreamer>*>(data);
        }), static_cast<GConnectFlags>(0));
    };
    m_handoffIds = { connectHandoff("preroll-handoff"), connectHandoff("handoff") };

    auto sinkPad = adoptGRef(gst_element_get_static_pad(m_sink.get(), "sink"));
    m_sinkPadProbeId = gst_pad_add_probe(sinkPad.get(), static_cast<GstPadProbeType>(GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM | GST_PAD_PROBE_TYPE_QUERY_DOWNSTREAM), reinterpret_cast<GstPadProbeCallback>(+[](GstPad* pad, GstPadProbeInfo* info, gpointer userData) -> GstPadProbeReturn {
        RefPtr self = static_cast<ThreadSafeWeakPtr<RealtimeIncomingSourceGStreamer>*>(userData)->get();
        if (!self)
            return GST_PAD_PROBE_REMOVE;

        if (info->type & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM) {
            GRefPtr event = GST_PAD_PROBE_INFO_EVENT(info);
            return self->handleDownstreamEvent(adoptGRef(gst_pad_get_parent_element(pad)), WTF::move(event));
        }

        auto query = GST_PAD_PROBE_INFO_QUERY(info);
        self->forEachClient([&](auto* appsrc) {
            auto srcSrcPad = adoptGRef(gst_element_get_static_pad(appsrc, "src"));
            gst_pad_peer_query(srcSrcPad.get(), query);
        });
        return GST_PAD_PROBE_OK;
    }), new ThreadSafeWeakPtr<RealtimeIncomingSourceGStreamer> { *this }, reinterpret_cast<GDestroyNotify>(+[](gpointer data) {
        delete static_cast<ThreadSafeWeakPtr<RealtimeIncomingSourceGStreamer>*>(data);
    }));
    return true;
}

void RealtimeIncomingSourceGStreamer::tearDown()
{
    if (!m_bin)
        return;

    g_object_set(m_sink.get(), "signal-handoffs", FALSE, nullptr);

    auto sinkPad = adoptGRef(gst_element_get_static_pad(m_sink.get(), "sink"));
    gst_pad_remove_probe(sinkPad.get(), m_sinkPadProbeId);
    for (auto handoffId : m_handoffIds)
        g_signal_handler_disconnect(m_sink.get(), handoffId);

    {
        Locker locker { m_sinkLock };
        m_sink = nullptr;
    }
    m_bin = nullptr;
}

const RealtimeMediaSourceCapabilities& RealtimeIncomingSourceGStreamer::capabilities()
{
    return RealtimeMediaSourceCapabilities::emptyCapabilities();
}

bool RealtimeIncomingSourceGStreamer::hasClient(const GRefPtr<GstElement>& appsrc)
{
    Locker lock { m_clientLock };
    for (auto& client : m_clients.values()) {
        if (client == appsrc)
            return true;
    }
    return false;
}

int RealtimeIncomingSourceGStreamer::registerClient(GRefPtr<GstElement>&& appsrc)
{
    Locker lock { m_clientLock };
    static Atomic<int> counter = 1;
    auto clientId = counter.exchangeAdd(1);

    m_clients.add(clientId, WTF::move(appsrc));
    return clientId;
}

void RealtimeIncomingSourceGStreamer::unregisterClient(int clientId)
{
    Locker lock { m_clientLock };
    GST_DEBUG_OBJECT(m_bin.get(), "Unregistering client %d", clientId);
    m_clients.remove(clientId);
}

void RealtimeIncomingSourceGStreamer::forEachClient(Function<void(GstElement*)>&& applyFunction)
{
    Locker lock { m_clientLock };
    for (auto& client : m_clients.values())
        applyFunction(client.get());
}

GRefPtr<GstElement> RealtimeIncomingSourceGStreamer::sink() const
{
    Locker locker { m_sinkLock };
    return m_sink;
}

void RealtimeIncomingSourceGStreamer::handleUpstreamEvent(GRefPtr<GstEvent>&& event)
{
    auto sink = this->sink();
    if (!sink)
        return;

    GST_DEBUG_OBJECT(sink.get(), "Handling %" GST_PTR_FORMAT, event.get());
    auto pad = adoptGRef(gst_element_get_static_pad(sink.get(), "sink"));
    gst_pad_push_event(pad.get(), event.leakRef());
}

bool RealtimeIncomingSourceGStreamer::handleUpstreamQuery(GstQuery* query)
{
    auto sink = this->sink();
    if (!sink)
        return false;

    GST_DEBUG_OBJECT(sink.get(), "Handling %" GST_PTR_FORMAT, query);
    auto pad = adoptGRef(gst_element_get_static_pad(sink.get(), "sink"));
    return gst_pad_peer_query(pad.get(), query);
}

GstPadProbeReturn RealtimeIncomingSourceGStreamer::handleDownstreamEvent(GRefPtr<GstElement>&& sink, GRefPtr<GstEvent>&& event)
{
    if (!sink) [[unlikely]]
        return GST_PAD_PROBE_REMOVE;

    switch (GST_EVENT_TYPE(event.get())) {
    case GST_EVENT_STREAM_START:
    case GST_EVENT_CAPS:
    case GST_EVENT_SEGMENT:
    case GST_EVENT_STREAM_COLLECTION:
        return GST_PAD_PROBE_OK;
    case GST_EVENT_LATENCY: {
        GstClockTime minLatency, maxLatency;
        if (gst_base_sink_query_latency(GST_BASE_SINK(sink.get()), nullptr, nullptr, &minLatency, &maxLatency)) {
            forEachClient([&](auto* appsrc) {
                GST_DEBUG_OBJECT(sink.get(), "Setting client latency to min %" GST_TIME_FORMAT " max %" GST_TIME_FORMAT, GST_TIME_ARGS(minLatency), GST_TIME_ARGS(maxLatency));
                g_object_set(appsrc, "min-latency", minLatency, "max-latency", maxLatency, nullptr);
            });
        }
        return GST_PAD_PROBE_OK;
    }
    case GST_EVENT_TAG: {
        // Prevent overhead at startup, when baseparse emits many tag events with small bitrate updates, by applying some backpressure.
        constexpr auto tagUpdateTimeout = 1_s;
        const auto now = MonotonicTime::now();
        if (now - m_lastTagUpdate < tagUpdateTimeout)
            return GST_PAD_PROBE_DROP;

        m_lastTagUpdate = now;
        break;
    }

    default:
        break;
    }

    forEachClient([&](auto* appsrc) {
        auto pad = adoptGRef(gst_element_get_static_pad(appsrc, "src"));
        GST_DEBUG_OBJECT(sink.get(), "Forwarding event %" GST_PTR_FORMAT " to client %" GST_PTR_FORMAT, event.get(), appsrc);
        gst_pad_push_event(pad.get(), event.ref());
    });

    return GST_PAD_PROBE_OK;
}

#undef GST_CAT_DEFAULT

} // namespace WebCore

#endif // USE(GSTREAMER_WEBRTC)
