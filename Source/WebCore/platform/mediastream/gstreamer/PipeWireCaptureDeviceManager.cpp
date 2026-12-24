/*
 * Copyright (C) 2025 Igalia S.L.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Library General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Library General Public License for more details.
 *
 * You should have received a copy of the GNU Library General Public License
 * aint with this library; see the file COPYING.LIB.  If not, write to
 * the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301, USA.
 */

#include "config.h"
#include "PipeWireCaptureDeviceManager.h"

#if ENABLE(MEDIA_STREAM) && USE(GSTREAMER)

#include "GStreamerCaptureDeviceManager.h"
#include "GStreamerVideoCaptureSource.h"
#include "MockRealtimeMediaSourceCenter.h"
#include <poll.h>
#include <wtf/Scope.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/unix/UnixFileDescriptor.h>

namespace WebCore {

GST_DEBUG_CATEGORY(webkit_pipewire_capture_device_manager_debug);
#define GST_CAT_DEFAULT webkit_pipewire_capture_device_manager_debug

// The PipeWire remote the portal opened. A GstDevice listed from it refers to the file descriptor by its number, so
// the devices keep it open.
class PipeWireRemote final : public ThreadSafeRefCounted<PipeWireRemote> {
public:
    static Ref<PipeWireRemote> create(int fd) { return adoptRef(*new PipeWireRemote(fd)); }
    int fd() const { return m_fd.value(); }

    bool isConnected() const
    {
        struct pollfd pollDescriptor = { m_fd.value(), POLLIN, 0 };
        return poll(&pollDescriptor, 1, 0) >= 0 && !(pollDescriptor.revents & (POLLHUP | POLLERR | POLLNVAL));
    }

private:
    explicit PipeWireRemote(int fd)
        : m_fd(fd, UnixFileDescriptor::Adopt)
    {
    }

    UnixFileDescriptor m_fd;
};

RefPtr<PipeWireCaptureDeviceManager> PipeWireCaptureDeviceManager::create(OptionSet<CaptureDevice::DeviceType> deviceTypes)
{
    return adoptRef(*new PipeWireCaptureDeviceManager(deviceTypes));
}

PipeWireCaptureDeviceManager::PipeWireCaptureDeviceManager(OptionSet<CaptureDevice::DeviceType> deviceTypes)
    : m_deviceTypes(deviceTypes)
    , m_pipewireDeviceProvider(adoptGRef(gst_device_provider_factory_get_by_name("pipewiredeviceprovider")))
{
    static std::once_flag onceFlag;
    std::call_once(onceFlag, [] {
        GST_DEBUG_CATEGORY_INIT(webkit_pipewire_capture_device_manager_debug, "webkitpipewirecapturedevicemanager", 0, "WebKit PipeWire Capture Device Manager");
    });
}

PipeWireCaptureDeviceManager::~PipeWireCaptureDeviceManager()
{
    notifyDevicesComputed();
    m_portal = nullptr;
}

void PipeWireCaptureDeviceManager::notifyDevicesComputed()
{
    auto callbacks = std::exchange(m_pendingDeviceCallbacks, { });
    for (auto& callback : callbacks)
        callback();
}

bool PipeWireCaptureDeviceManager::provisionDevices(PipeWireRemote* remote)
{
    g_object_set(m_pipewireDeviceProvider.get(), "fd", remote ? remote->fd() : -1, nullptr);
    if (!gst_device_provider_start(m_pipewireDeviceProvider.get())) {
        GST_WARNING("Unable to list the devices of the PipeWire remote");
        return false;
    }

    GList* devices = gst_device_provider_get_devices(m_pipewireDeviceProvider.get());
    GST_DEBUG("Provisioning VideoCaptureDeviceManager with %u device(s).", g_list_length(devices));
    bool hasDevices = devices;
    auto& manager = GStreamerVideoCaptureDeviceManager::singleton();
    while (devices) {
        auto device = adoptGRef(GST_DEVICE_CAST(devices->data));
        if (remote) {
            remote->ref();
            g_object_set_data_full(G_OBJECT(device.get()), "webkit-pipewire-remote", remote, [](gpointer data) {
                static_cast<PipeWireRemote*>(data)->deref();
            });
        }
        manager.addDevice(WTF::move(device));
        devices = g_list_delete_link(devices, devices);
    }

    gst_device_provider_stop(m_pipewireDeviceProvider.get());
    return hasDevices;
}

void PipeWireCaptureDeviceManager::computeCaptureDevices(CompletionHandler<void()>&& callback)
{
    if (MockRealtimeMediaSourceCenter::mockRealtimeMediaSourceCenterEnabled()) {
        m_isCameraAccessAllowed = true;
        callback();
        return;
    }

    if (!m_pipewireDeviceProvider || !gstObjectHasProperty(GST_OBJECT_CAST(m_pipewireDeviceProvider.get()), "fd"_s)) {
        GST_WARNING("PipeWire Device Provider is missing or too old. Please install PipeWire >= 0.3.64.");
        callback();
        return;
    }

    // Every getUserMedia() and enumerateDevices() call ends up here, and the portal raises a dialog
    // for each request it is sent, so the remote is opened once and kept, until PipeWire goes away or the remote has no
    // camera any more. The device provider would wait forever on a lost connection that a source still uses.
    if (m_pipewireRemote) {
        if (m_pipewireRemote->isConnected() && provisionDevices(m_pipewireRemote.get())) {
            callback();
            return;
        }
        m_pipewireRemote = nullptr;
    }

    m_pendingDeviceCallbacks.append(WTF::move(callback));
    if (m_pendingDeviceCallbacks.size() > 1) {
        GST_DEBUG("Camera portal request already in flight");
        return;
    }

    m_isCameraAccessAllowed = false;

    GST_DEBUG("Checking with Camera portal");
    auto isCameraPresent = [&] -> Expected<bool, DesktopPortalError> {
        auto portal = DesktopPortalCamera::create();
        if (!portal)
            return makeUnexpected(portal.error());
        m_portal = WTF::move(*portal);
        return m_portal->isCameraPresent();
    }();

    if (!isCameraPresent && isCameraPresent.error() == DesktopPortalError::Failed) {
        GST_WARNING("The Camera portal gave no answer, not listing any camera");
        notifyDevicesComputed();
        return;
    }

    if (!isCameraPresent.value_or(false)) {
        // Device monitors leave the PipeWire device provider out once registerWebKitGStreamerElements() has taken its
        // rank away, and the cameras PipeWire takes from libcamera often have no other provider: list the cameras of
        // the default PipeWire remote here.
        GST_DEBUG("Portal not present or has no camera, using the default PipeWire remote");
        m_isCameraAccessAllowed = true;
        provisionDevices(nullptr);
        notifyDevicesComputed();
        return;
    }

    GST_DEBUG("Attempting to access the camera");
    m_portal->accessCamera([this](auto fd) mutable {
        if (!fd)
            GST_DEBUG("Camera access unavailable");
        else {
            GST_DEBUG("FD from portal: %d", *fd);
            m_pipewireRemote = PipeWireRemote::create(*fd);
            m_isCameraAccessAllowed = true;
            provisionDevices(m_pipewireRemote.get());
        }

        notifyDevicesComputed();
    });
}

CaptureSourceOrError PipeWireCaptureDeviceManager::createCaptureSource(const CaptureDevice& device, MediaDeviceHashSalts&& hashSalts, const MediaConstraints* constraints)
{
    GST_DEBUG("Creating capture source for device %s", device.persistentId().ascii().data());
    if (MockRealtimeMediaSourceCenter::mockRealtimeMediaSourceCenterEnabled())
        return GStreamerVideoCaptureSource::create(String { device.persistentId() }, WTF::move(hashSalts), constraints);

    // We don't support audio capture yet.
    if (!m_deviceTypes.contains(CaptureDevice::DeviceType::Camera))
        return CaptureSourceOrError({ { }, MediaAccessDenialReason::PermissionDenied });

    return GStreamerVideoCaptureSource::create(String { device.persistentId() }, WTF::move(hashSalts), constraints);
}

#undef GST_CAT_DEFAULT

} // namespace WebCore

#endif // ENABLE(MEDIA_STREAM) && USE(GSTREAMER)
