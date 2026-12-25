#include <DriverKit/DriverKit.h>
#include <USBDriverKit/USBDriverKit.h>
#include <new>
#include <time.h>
#include "USBTransportDriver.h"
#include "USBTransportUserClient.h"
#include "USBDriverValidation.h"

#define super IOService

struct Transfer {
    IOBufferMemoryDescriptor *dma;
    uint8_t *bytes;
    OSAction *completionAction;
    bool pending;
};

struct TransferID {
    uint32_t stream;
    uint32_t flight;
};

struct USBTransportStream {
    IOUSBHostInterface *iface;
    IOUSBHostPipe *pipe;
    USBDriverStreamConfig config;
    USBDriverStreamStats stats;
    IOBufferMemoryDescriptor *ringMemory;
    USBDriverRingHeader *ring;
    uint64_t ringBytes;
    uint64_t stride;
    Transfer transfers[kUSBDriverMaxInFlightTransfers];
    uint32_t inFlight;
    bool configured;
    bool running;
    bool suspended;
    bool exported;
    uint64_t generation;
};

struct USBTransportDriver_IVars {
    IOUSBHostDevice *device;
    IODispatchQueue *ioQueue;
    IOUSBHostInterface *interfaces[kUSBDriverMaxInterfaces];
    uint8_t alternate[kUSBDriverMaxInterfaces];
    USBDriverDeviceInfo info;
    USBDriverEndpointDescriptorInfo endpoints[kUSBDriverMaxEndpoints];
    USBTransportStream streams[kUSBDriverMaxStreams];
    USBDriverSessionState session;
    USBTransportUserClient *activeClient;
    bool poweredOn;
    USBDriverTeardown teardown;
    uint64_t nextGeneration;
    OSAction *controlAction;
    IOBufferMemoryDescriptor *controlBuffer;
    uint8_t *controlBytes;
    uint16_t controlLength;
    bool controlIn;
    bool controlReady;
    bool controlDraining;
    USBDriverControlResult controlResult;
};

namespace {

uint64_t linkSpeed(uint8_t speed) {
    switch (speed) {
        case kIOUSBHostConnectionSpeedLow: return kIOUSBLinkSpeedLow;
        case kIOUSBHostConnectionSpeedFull: return kIOUSBLinkSpeedFull;
        case kIOUSBHostConnectionSpeedHigh: return kIOUSBLinkSpeedHigh;
        case kIOUSBHostConnectionSpeedSuper: return kIOUSBLinkSpeed5Gbps;
        case kIOUSBHostConnectionSpeedSuperPlus: return kIOUSBLinkSpeed10Gbps;
        case kIOUSBHostConnectionSpeedSuperPlusBy2: return kIOUSBLinkSpeed20Gbps;
        default: return 0;
    }
}

IOReturn cacheEndpoints(USBTransportDriver_IVars *v, const IOUSBConfigurationDescriptor *config) {
    const IOUSBDescriptorHeader *cursor = nullptr;
    while (auto *iface = IOUSBGetNextInterfaceDescriptor(config, cursor)) {
        if (iface->bLength < sizeof(*iface) || iface->bInterfaceNumber >= kUSBDriverMaxInterfaces)
            return kIOReturnBadArgument;
        cursor = reinterpret_cast<const IOUSBDescriptorHeader *>(iface);
        const IOUSBDescriptorHeader *previous = nullptr;
        while (auto *ep = IOUSBGetNextEndpointDescriptor(config, iface, previous)) {
            if (ep->bLength < sizeof(*ep)) return kIOReturnBadArgument;
            if (v->info.num_endpoints >= kUSBDriverMaxEndpoints) return kIOReturnNoSpace;
            auto &out = v->endpoints[v->info.num_endpoints++];
            out.interface_number = iface->bInterfaceNumber;
            out.alternate_setting = iface->bAlternateSetting;
            out.endpoint_address = ep->bEndpointAddress;
            out.attributes = ep->bmAttributes;
            out.transfer_type = IOUSBGetEndpointType(ep);
            out.max_packet_size = ep->wMaxPacketSize & kIOUSBEndpointDescriptorPacketSize;
            out.interval = ep->bInterval;
            previous = reinterpret_cast<const IOUSBDescriptorHeader *>(ep);
        }
    }
    return kIOReturnSuccess;
}

IOReturn openInterfaces(USBTransportDriver *driver, USBTransportDriver_IVars *v,
                        const IOUSBConfigurationDescriptor *config) {
    if (config->bLength < sizeof(*config) || config->wTotalLength < sizeof(*config) ||
        !config->bNumInterfaces || config->bNumInterfaces > kUSBDriverMaxInterfaces)
        return kIOReturnBadArgument;
    auto result = cacheEndpoints(v, config);
    if (result) return result;
    v->info.active_configuration = config->bConfigurationValue;
    uintptr_t iterator = 0;
    result = v->device->CreateInterfaceIterator(&iterator);
    if (result) return result;
    while (v->info.num_interfaces < config->bNumInterfaces) {
        IOUSBHostInterface *iface = nullptr;
        result = v->device->CopyInterface(iterator, &iface);
        if (result || !iface) {
            if (!result) result = kIOReturnNotFound;
            break;
        }
        auto *desc = iface->GetInterfaceDescriptor(config);
        if (!desc || desc->bLength < sizeof(*desc) ||
            desc->bInterfaceNumber >= kUSBDriverMaxInterfaces || v->interfaces[desc->bInterfaceNumber]) {
            iface->release();
            result = kIOReturnBadArgument;
            break;
        }
        result = iface->Open(driver, 0, nullptr);
        if (result) {
            iface->release();
            break;
        }
        v->interfaces[desc->bInterfaceNumber] = iface;
        v->alternate[desc->bInterfaceNumber] = desc->bAlternateSetting;
        ++v->info.num_interfaces;
    }
    auto destroy = v->device->DestroyInterfaceIterator(iterator);
    return result ? result : destroy;
}

IOReturn probeDevice(USBTransportDriver *driver, USBTransportDriver_IVars *v) {
    auto *device = v->device;
    auto *desc = device->CopyDeviceDescriptor();
    if (!desc) return kIOReturnNoDevice;
    auto &info = v->info;
    if (desc->bLength < sizeof(*desc) || desc->idVendor != kUSBDriverVendorID ||
        desc->idProduct != kUSBDriverProductID || !desc->bNumConfigurations) {
        IOUSBHostFreeDescriptor(desc);
        return kIOReturnNoDevice;
    }
    info.protocol_version = kUSBDriverProtocolVersion;
    info.vendor_id = desc->idVendor;
    info.product_id = desc->idProduct;
    info.bcd_device = desc->bcdDevice;
    info.device_class = desc->bDeviceClass;
    info.device_subclass = desc->bDeviceSubClass;
    info.device_protocol = desc->bDeviceProtocol;
    info.max_packet_size_0 = desc->bMaxPacketSize0;
    info.num_configurations = desc->bNumConfigurations;
    IOUSBHostFreeDescriptor(desc);
    uint8_t speed = 0;
    if (!device->GetSpeed(&speed)) info.link_speed_bps = linkSpeed(speed);

    auto *config = device->CopyConfigurationDescriptor(driver);
    IOReturn result = kIOReturnSuccess;
    if (!config) {
        config = device->CopyConfigurationDescriptor(uint8_t{0});
        if (!config) return kIOReturnNoDevice;
        if (config->bLength < sizeof(*config) || !config->bConfigurationValue)
            result = kIOReturnBadArgument;
        else
            result = device->SetConfiguration(config->bConfigurationValue, false);
    }
    if (!result) result = openInterfaces(driver, v, config);
    IOUSBHostFreeDescriptor(config);
    return result;
}

void releaseStream(USBTransportStream &s) {
    for (auto &t : s.transfers) {
        OSSafeReleaseNULL(t.completionAction);
        OSSafeReleaseNULL(t.dma);
    }
    OSSafeReleaseNULL(s.ringMemory);
    OSSafeReleaseNULL(s.pipe);
    s = {};
}

void releaseTransport(USBTransportDriver_IVars *v) {
    for (auto &stream : v->streams) releaseStream(stream);
    OSSafeReleaseNULL(v->controlAction);
    OSSafeReleaseNULL(v->controlBuffer);
    for (auto *&iface : v->interfaces) OSSafeReleaseNULL(iface);
    OSSafeReleaseNULL(v->device);
}

void setActive(USBTransportStream &s, bool active) {
    s.stats.active = active;
    __atomic_store_n(&s.ring->active, uint32_t(active), __ATOMIC_RELEASE);
}

void recordError(USBTransportStream &s, IOReturn status) {
    ++s.stats.error_count;
    s.stats.last_error_code = status;
}

IOReturn submit(USBTransportStream &s, Transfer &t) {
    auto result = s.pipe->AsyncIO(t.dma, s.config.slot_size, t.completionAction, 0);
    if (!result) {
        t.pending = true;
        ++s.inFlight;
    }
    return result;
}

IOReturn getBufferBytes(IOBufferMemoryDescriptor *memory, uint64_t length, uint8_t **bytes) {
    IOAddressSegment range{};
    auto result = memory->SetLength(length);
    if (!result) result = memory->GetAddressRange(&range);
    if (result) return result;
    if (!range.address || range.length < length) return kIOReturnNoSpace;
    *bytes = reinterpret_cast<uint8_t *>(range.address);
    return kIOReturnSuccess;
}

} // namespace

bool USBTransportDriver::init() {
    if (!super::init()) return false;
    ivars = IONewZero(USBTransportDriver_IVars, 1);
    if (!ivars) return false;
    new (ivars) USBTransportDriver_IVars{};
    ivars->poweredOn = true;
    return true;
}

void USBTransportDriver::free() {
    if (ivars) {
        releaseTransport(ivars);
        OSSafeReleaseNULL(ivars->ioQueue);
        ivars->~USBTransportDriver_IVars();
    }
    IOSafeDeleteNULL(ivars, USBTransportDriver_IVars, 1);
    super::free();
}

kern_return_t USBTransportDriver::Start_Impl(IOService *provider) {
    auto result = Start(provider, SUPERDISPATCH);
    if (result) return result;
    auto *device = OSDynamicCast(IOUSBHostDevice, provider);
    if (!device) return kIOReturnBadArgument;
    result = IODispatchQueue::Create("USBTransportIOQueue", 0, 0, &ivars->ioQueue);
    if (!result) result = SetDispatchQueue("USBTransportIOQueue", ivars->ioQueue);
    if (result) return result;
    retain();
    device->retain();
    ivars->ioQueue->DispatchAsync(^{
        // Stop is serialized on this queue, including during configuration.
        if (!ivars->teardown.terminating()) {
            auto status = device->Open(this, 0, 0);
            if (!status) {
                device->retain();
                ivars->device = device;
                status = probeDevice(this, ivars);
            }
            if (!status) status = RegisterService();
            if (status) CloseTransport(status);
        }
        device->release();
        release();
    });
    return kIOReturnSuccess;
}

kern_return_t USBTransportDriver::NewUserClient_Impl(uint32_t type, IOUserClient **userClient) {
    if (!userClient) return kIOReturnBadArgument;
    *userClient = nullptr;
    if (type) return kIOReturnUnsupported;
    IOService *client = nullptr;
    auto result = Create(this, "UserClientProperties", &client);
    if (result) return result;
    *userClient = OSDynamicCast(USBTransportUserClient, client);
    if (!*userClient) {
        OSSafeReleaseNULL(client);
        return kIOReturnUnsupported;
    }
    return kIOReturnSuccess;
}

// All submissions, callbacks and drain transitions run on USBTransportIOQueue.
// Synchronous USB abort is the provider barrier. A dispatched callback may
// still be queued locally, so retire its action identity before reusing DMA.
kern_return_t USBTransportDriver::DrainStream(uint32_t index, bool suspend) {
    auto &s = ivars->streams[index];
    s.suspended = suspend;
    s.running = false;
    setActive(s, false);
    auto status = s.inFlight ? s.pipe->Abort(kIOUSBAbortSynchronous, kIOReturnAborted, nullptr)
                             : kIOReturnSuccess;
    if (!ivars->teardown.aborted(status)) {
        CloseTransport(status);
        return status;
    }
    if (!suspend) s.generation = 0;
    for (auto &t : s.transfers) {
        if (!t.pending) continue;
        t.pending = false;
        --s.inFlight;
        auto *action = t.completionAction;
        t.completionAction = nullptr;
        if (action->Cancel(^{})) ivars->ioQueue->DispatchAsync(^{ action->release(); });
        else action->release();
    }
    return kIOReturnSuccess;
}

static bool notifyFailure(USBTransportStream &s, USBTransportUserClient *client, IOReturn status) {
    recordError(s, status);
    if (!client || !s.generation) return true;
    auto record = usb_driver_terminal_record(s.config.stream_index, s.generation, status,
                                             clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW));
    s.generation = 0;
    return client->EmitCompletion(nullptr, &record);
}

void USBTransportDriver::FailStream(uint32_t index, IOReturn status) {
    if (notifyFailure(ivars->streams[index], ivars->activeClient, status))
        DrainStream(index, false);
    else
        CloseTransport(status);
}

void USBTransportDriver::CloseTransport(IOReturn reason) {
    auto &teardown = ivars->teardown;
    if (!teardown.beginClose()) return;
    for (auto &s : ivars->streams) {
        if (!s.configured) continue;
        setActive(s, false);
        if (s.generation) notifyFailure(s, ivars->activeClient, reason ? reason : kIOReturnOffline);
        if (s.inFlight && teardown.aborted(s.pipe->Abort(kIOUSBAbortSynchronous, kIOReturnAborted, nullptr))) {
            for (auto &t : s.transfers) t.pending = false;
        }
    }
    if (ivars->controlAction)
        ivars->controlDraining = !teardown.aborted(
            ivars->device->AbortDeviceRequests(this, kIOUSBAbortSynchronous, kIOReturnAborted));
    if (ivars->activeClient) ivars->activeClient->Disconnect();
    ivars->activeClient = nullptr;
    if (ivars->session.is_owned()) ivars->session.force_disconnect(ivars->session.owner_id());
    for (auto *&iface : ivars->interfaces) teardown.close(iface, this);
    teardown.close(ivars->device, this);
    if (reason) Terminate(0);
}

kern_return_t USBTransportDriver::FinishStop(IOService *provider) {
    return ivars->teardown.finish(this, provider, [&] {
        releaseTransport(ivars);
        return Stop(provider, SUPERDISPATCH);
    });
}

kern_return_t USBTransportDriver::Stop_Impl(IOService *provider) {
    auto &teardown = ivars->teardown;
    CloseTransport(0);
    if (!teardown.beginStop(this, provider)) return kIOReturnSuccess;

    auto cancelled = ^{
        ivars->ioQueue->DispatchAsync(^{
            if (ivars->teardown.cancelled()) FinishStop(provider);
        });
    };
    for (auto &s : ivars->streams) {
        for (auto &t : s.transfers) {
            if (!ivars->interfaces[s.config.interface_number]) t.pending = false;
            teardown.cancel(t.completionAction, t.pending, cancelled);
        }
    }
    if (!ivars->device) ivars->controlDraining = false;
    teardown.cancel(ivars->controlAction, ivars->controlDraining, cancelled);
    if (teardown.error()) {
        IOLog("USB teardown failed (abort 0x%x, close 0x%x, cancel 0x%x)\n",
              teardown.abortError, teardown.closeError, teardown.cancelError);
    }
    if (!teardown.quiescing()) return FinishStop(provider);

    // Drain queued callbacks first. Sleep releases the queue so USB can still
    // complete, with one deadline shared by all rejected cancellations.
    ivars->ioQueue->DispatchAsync(^{
        ivars->teardown.quiesce([&] {
            const auto deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 1'000'000'000;
            ivars->ioQueue->SleepWithDeadline(&ivars->teardown, kIOTimerClockUptimeRaw, deadline);
        }, cancelled);
    });
    return kIOReturnSuccess;
}

kern_return_t USBTransportDriver::SetPowerState_Impl(uint32_t powerFlags) {
    const bool on = (powerFlags & kIOServicePowerCapabilityOn) != 0;
    if (!ivars->teardown.terminating() && on != ivars->poweredOn) {
        ivars->poweredOn = on;
        if (!on) DrainControl();
        for (auto &s : ivars->streams) {
            if (ivars->teardown.terminating()) break;
            if (!on && s.running) {
                DrainStream(s.config.stream_index, true);
            } else if (on && s.suspended && ivars->session.is_owned()) {
                FillPipeline(s.config.stream_index);
            }
        }
    }
    return SetPowerState(powerFlags, SUPERDISPATCH);
}

kern_return_t USBTransportDriver::AcquireSession(USBTransportUserClient *client) {
    if (ivars->teardown.terminating()) return kIOReturnOffline;
    if (!client || !client->OwnerId()) return kIOReturnBadArgument;
    if (ivars->session.open(client->OwnerId()) != kUSBDriverStatusOK) return kIOReturnExclusiveAccess;
    ivars->activeClient = client;
    return kIOReturnSuccess;
}

bool USBTransportDriver::IsSessionOwner(uint64_t ownerId) {
    return !ivars->teardown.terminating() && ivars->session.is_owner(ownerId);
}

kern_return_t USBTransportDriver::StopAllStreams() {
    for (auto &s : ivars->streams) {
        if (!s.configured) continue;
        auto status = DrainStream(s.config.stream_index, false);
        if (status) return status;
        releaseStream(s);
    }
    auto status = DrainControl();
    ivars->controlReady = false;
    return status;
}

kern_return_t USBTransportDriver::ReleaseSession(uint64_t ownerId) {
    if (ivars->session.close(ownerId) != kUSBDriverStatusOK) return kIOReturnNotPermitted;
    ivars->activeClient = nullptr;
    return StopAllStreams();
}

void USBTransportDriver::ForceReleaseSession(uint64_t ownerId) {
    if (ivars->session.force_disconnect(ownerId) == kUSBDriverStatusOK) {
        ivars->activeClient = nullptr;
        StopAllStreams();
    }
}

kern_return_t USBTransportDriver::GetDeviceInfo(USBDriverDeviceInfo *outInfo) {
    if (!outInfo) return kIOReturnBadArgument;
    if (ivars->teardown.terminating()) return kIOReturnOffline;
    *outInfo = ivars->info;
    outInfo->session_active = ivars->session.is_owned();
    return kIOReturnSuccess;
}

kern_return_t USBTransportDriver::GetDescriptors(uint8_t *outBuf, uint32_t capacity,
                                                uint32_t *outBytesWritten) {
    if (!outBuf || !outBytesWritten) return kIOReturnBadArgument;
    *outBytesWritten = 0;
    if (ivars->teardown.terminating()) return kIOReturnOffline;
    const uint32_t size = ivars->info.num_endpoints * sizeof(ivars->endpoints[0]);
    if (capacity < size || size > sizeof(ivars->endpoints)) return kIOReturnNoSpace;
    if (size) memcpy(outBuf, ivars->endpoints, size);
    *outBytesWritten = size;
    return kIOReturnSuccess;
}

kern_return_t USBTransportDriver::DrainControl() {
    if (!ivars->controlAction) return kIOReturnSuccess;
    auto status = ivars->device->AbortDeviceRequests(this, kIOUSBAbortSynchronous, kIOReturnAborted);
    if (!ivars->teardown.aborted(status)) {
        CloseTransport(status);
        return status;
    }
    ControlComplete_Impl(ivars->controlAction, kIOReturnAborted, 0);
    return kIOReturnSuccess;
}

void USBTransportDriver::ControlComplete_Impl(OSAction *action, IOReturn status, uint32_t transferred) {
    if (ivars->teardown.callbacksRetired() || action != ivars->controlAction) return;
    if (ivars->teardown.terminating()) {
        if (ivars->teardown.completed(ivars->controlDraining))
            ivars->ioQueue->Wakeup(&ivars->teardown);
        return;
    }
    auto &result = ivars->controlResult;
    if (*static_cast<const uint64_t *>(action->GetReference()) != result.token) return;
    result.status = transferred > ivars->controlLength ? kIOReturnOverrun : status;
    if (!result.status) {
        result.transferred = transferred;
        if (ivars->controlIn && transferred) memcpy(result.data, ivars->controlBytes, transferred);
    }
    ivars->controlReady = true;
    OSSafeReleaseNULL(ivars->controlAction);
    OSSafeReleaseNULL(ivars->controlBuffer);
}

kern_return_t USBTransportDriver::CancelControlTransfer(uint64_t token) {
    if (!token || token != ivars->controlResult.token) return kIOReturnNotFound;
    auto status = DrainControl();
    ivars->controlReady = false;
    return status;
}

kern_return_t USBTransportDriver::PeekControlResult(USBDriverControlResult *result) {
    if (ivars->controlAction) return kIOReturnBusy;
    if (!ivars->controlReady) return kIOReturnNotReady;
    *result = ivars->controlResult;
    return kIOReturnSuccess;
}

void USBTransportDriver::AcknowledgeControlResult() {
    ivars->controlReady = false;
}

kern_return_t USBTransportDriver::SubmitControlTransfer(const USBDriverControlRequest *req,
        const uint8_t *outPayload, uint32_t outPayloadLen) {
    if (!ivars->poweredOn || ivars->teardown.terminating()) return kIOReturnOffline;
    if (ivars->controlAction || ivars->controlReady) return kIOReturnBusy;
    bool in = false;
    if (outPayloadLen > kUSBDriverMaxControlPayload ||
        usb_driver_validate_control_request(req, sizeof(*req) + outPayloadLen, &in) != kUSBDriverStatusOK ||
        (outPayloadLen && !outPayload)) return kIOReturnBadArgument;
    // Configuration, alternate setting and address changes invalidate cached pipes.
    if ((req->bm_request_type & kIOUSBDeviceRequestTypeMask) == kIOUSBDeviceRequestTypeStandard && !in &&
        (req->b_request == kIOUSBDeviceRequestSetConfiguration ||
         req->b_request == kIOUSBDeviceRequestSetInterface ||
         req->b_request == kIOUSBDeviceRequestSetAddress)) return kIOReturnNotPermitted;

    IOBufferMemoryDescriptor *buffer = nullptr;
    uint8_t *bytes = nullptr;
    IOReturn result = kIOReturnSuccess;
    if (req->w_length) {
        result = ivars->device->CreateIOBuffer(in ? kIOMemoryDirectionIn : kIOMemoryDirectionOut,
                                                req->w_length, &buffer);
        if (!result) result = getBufferBytes(buffer, req->w_length, &bytes);
        if (!result && !in) memcpy(bytes, outPayload, outPayloadLen);
    }
    if (!result) result = CreateActionControlComplete(sizeof(uint64_t), &ivars->controlAction);
    if (!result) {
        *static_cast<uint64_t *>(ivars->controlAction->GetReference()) = req->token;
        ivars->controlResult = {};
        ivars->controlResult.token = req->token;
        result = ivars->device->AsyncDeviceRequest(this, req->bm_request_type, req->b_request,
            req->w_value, req->w_index, req->w_length, buffer, ivars->controlAction,
            req->timeout_ms ? req->timeout_ms : 5000);
    }
    if (result) {
        OSSafeReleaseNULL(ivars->controlAction);
        OSSafeReleaseNULL(buffer);
    } else {
        ivars->controlBuffer = buffer;
        ivars->controlBytes = bytes;
        ivars->controlLength = req->w_length;
        ivars->controlIn = in;
    }
    return result;
}

kern_return_t USBTransportDriver::ConfigureStream(const USBDriverStreamConfig *cfg) {
    uint64_t ringBytes = 0;
    if (usb_driver_validate_stream_config(cfg, &ringBytes) != kUSBDriverStatusOK)
        return kIOReturnBadArgument;
    if (!ivars->poweredOn || ivars->teardown.terminating()) return kIOReturnOffline;
    if (!(cfg->endpoint_address & kIOUSBEndpointDescriptorDirectionIn) ||
        cfg->transfer_type == kUSBDriverTransferIsochronous)
        return kIOReturnUnsupported;
    auto &s = ivars->streams[cfg->stream_index];
    if (s.running || s.suspended || s.inFlight) return kIOReturnBusy;
    // A memory type cannot be rebound after CopyClientMemoryForType, even
    // if the caller claims to have unmapped it. CloseSession is terminal.
    if (s.exported) return memcmp(&s.config, cfg, sizeof(*cfg)) ? kIOReturnBusy : kIOReturnSuccess;
    const auto number = cfg->interface_number;
    auto *iface = ivars->interfaces[number];
    if (!iface) return kIOReturnNotFound;
    bool found = false;
    for (uint32_t i = 0; i < ivars->info.num_endpoints; ++i) {
        const auto &ep = ivars->endpoints[i];
        if (ep.interface_number == number && ep.alternate_setting == cfg->alternate_setting &&
            ep.endpoint_address == cfg->endpoint_address && ep.transfer_type == cfg->transfer_type) {
            found = true;
            break;
        }
    }
    if (!found) return kIOReturnNotFound;
    for (auto &other : ivars->streams) {
        if (&other == &s || !other.configured || other.iface != iface) continue;
        if (other.config.alternate_setting != cfg->alternate_setting ||
            other.config.endpoint_address == cfg->endpoint_address) return kIOReturnBusy;
    }
    releaseStream(s);
    if (ivars->alternate[number] != cfg->alternate_setting) {
        auto result = iface->SelectAlternateSetting(cfg->alternate_setting);
        if (result) return result;
        ivars->alternate[number] = cfg->alternate_setting;
    }
    s.iface = iface;
    s.config = *cfg;
    s.stats.stream_index = cfg->stream_index;
    s.ringBytes = ringBytes;
    usb_driver_ring_slot_stride(cfg->slot_size, &s.stride);
    auto result = iface->CopyPipe(cfg->endpoint_address, &s.pipe);
    if (!result && !s.pipe) result = kIOReturnNotFound;
    if (!result) result = IOBufferMemoryDescriptor::Create(kIOMemoryDirectionInOut, ringBytes,
                                                          IOVMPageSize, &s.ringMemory);
    uint8_t *base = nullptr;
    if (!result) result = getBufferBytes(s.ringMemory, ringBytes, &base);
    if (!result) {
        s.ring = reinterpret_cast<USBDriverRingHeader *>(base);
        if (usb_driver_ring_init(base, ringBytes, cfg->stream_index, cfg->slot_count,
                                 cfg->slot_size) != kUSBDriverStatusOK) result = kIOReturnBadArgument;
    }
    for (uint32_t i = 0; !result && i < cfg->max_in_flight; ++i) {
        auto &t = s.transfers[i];
        result = iface->CreateIOBuffer(kIOMemoryDirectionIn, cfg->slot_size, &t.dma);
        if (!result) result = getBufferBytes(t.dma, cfg->slot_size, &t.bytes);
    }
    if (result) releaseStream(s);
    else s.configured = true;
    return result;
}

kern_return_t USBTransportDriver::StartStream(uint32_t streamIndex, uint64_t *outGeneration) {
    if (streamIndex >= kUSBDriverMaxStreams) return kIOReturnBadArgument;
    auto &s = ivars->streams[streamIndex];
    if (!ivars->poweredOn || ivars->teardown.terminating()) return kIOReturnOffline;
    if (!s.configured) return kIOReturnNotReady;
    if (s.running || s.suspended || s.inFlight) return kIOReturnBusy;
    if (usb_driver_ring_validate_header(s.ring, s.ringBytes) != kUSBDriverStatusOK)
        return kIOReturnBadArgument;
    auto generation = ++ivars->nextGeneration;
    if (!generation) generation = ++ivars->nextGeneration;
    if (usb_driver_ring_restart(s.ring, generation) != kUSBDriverStatusOK) return kIOReturnBusy;
    s.generation = generation;
    *outGeneration = generation;
    return FillPipeline(streamIndex);
}

kern_return_t USBTransportDriver::FillPipeline(uint32_t index) {
    auto &s = ivars->streams[index];
    s.suspended = false;
    s.running = true;
    for (uint32_t i = 0; i < s.config.max_in_flight; ++i) {
        auto &t = s.transfers[i];
        IOReturn status = kIOReturnSuccess;
        if (!t.completionAction) {
            status = CreateActionStreamIOComplete(sizeof(TransferID), &t.completionAction);
            if (!status) *static_cast<TransferID *>(t.completionAction->GetReference()) = {index, i};
        }
        if (!status) status = submit(s, t);
        if (status) {
            FailStream(index, status);
            return status;
        }
    }
    setActive(s, true);
    return kIOReturnSuccess;
}

kern_return_t USBTransportDriver::StopStream(uint32_t streamIndex) {
    if (streamIndex >= kUSBDriverMaxStreams) return kIOReturnBadArgument;
    auto &s = ivars->streams[streamIndex];
    if (!s.configured) return kIOReturnNotReady;
    if (__atomic_load_n(&s.ring->borrowed, __ATOMIC_ACQUIRE)) return kIOReturnBusy;
    return DrainStream(streamIndex, false);
}

kern_return_t USBTransportDriver::ResetPipe(uint32_t index) {
    if (index >= kUSBDriverMaxStreams) return kIOReturnBadArgument;
    auto &s = ivars->streams[index];
    if (!s.configured || !ivars->poweredOn) return kIOReturnNotReady;
    const bool resume = s.running;
    auto status = DrainStream(index, resume);
    if (status) return status;
    status = s.pipe->ClearStall(true);
    if (status) {
        FailStream(index, status);
        return status;
    }
    ++s.stats.stall_recoveries;
    return resume ? FillPipeline(index) : kIOReturnSuccess;
}

kern_return_t USBTransportDriver::GetStreamStats(uint32_t streamIndex, USBDriverStreamStats *outStats) {
    if (streamIndex >= kUSBDriverMaxStreams || !outStats) return kIOReturnBadArgument;
    auto &s = ivars->streams[streamIndex];
    if (!s.configured) return kIOReturnNotReady;
    *outStats = s.stats;
    outStats->producer_index = __atomic_load_n(&s.ring->producer_index, __ATOMIC_ACQUIRE);
    outStats->consumer_index = __atomic_load_n(&s.ring->consumer_index, __ATOMIC_ACQUIRE);
    return kIOReturnSuccess;
}

kern_return_t USBTransportDriver::CopyStreamRingMemory(uint32_t streamIndex, IOMemoryDescriptor **memory) {
    if (!memory || streamIndex >= kUSBDriverMaxStreams) return kIOReturnBadArgument;
    *memory = nullptr;
    auto &s = ivars->streams[streamIndex];
    if (!s.configured || !s.ringMemory) return kIOReturnNotReady;
    s.exported = true;
    s.ringMemory->retain();
    *memory = s.ringMemory;
    return kIOReturnSuccess;
}

static void publish(USBTransportStream &s, Transfer &t, uint32_t count, USBTransportUserClient *client) {
    USBDriverCompletionRecord record{};
    record.stream_index = s.config.stream_index;
    record.generation = s.generation;
    record.byte_length = count;
    record.host_monotonic_ns = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    s.stats.last_completion_ns = record.host_monotonic_ns;
    s.stats.bytes_transferred += count;
    if (count < s.config.slot_size) ++s.stats.short_packets;

    // Reserve only when DMA finishes. The shared producer API permits one uncommitted slot.
    uint8_t *slot = nullptr;
    auto status = usb_driver_ring_producer_acquire(s.ring, s.ring, s.ringBytes, &record.slot_index, &slot);
    auto *base = reinterpret_cast<uint8_t *>(s.ring);
    // The client can write the header. Check the returned address against private geometry.
    if (status == kUSBDriverStatusOK && record.slot_index < s.config.slot_count &&
        slot == base + sizeof(*s.ring) + s.stride * record.slot_index &&
        client) {
        memcpy(slot, t.bytes, count);
        if (client->EmitCompletion(s.ring, &record)) {
            ++s.stats.frames_completed;
            return;
        }
    }
    usb_driver_ring_producer_record_drop(s.ring);
    ++s.stats.frames_dropped;
}

void USBTransportDriver::StreamIOComplete_Impl(OSAction *action, IOReturn status,
                                               uint32_t actualByteCount, uint64_t) {
    if (ivars->teardown.callbacksRetired()) return;
    auto *id = static_cast<const TransferID *>(action->GetReference());
    if (!id || id->stream >= kUSBDriverMaxStreams || id->flight >= kUSBDriverMaxInFlightTransfers)
        return;
    auto &s = ivars->streams[id->stream];
    auto &t = s.transfers[id->flight];
    if (!t.pending || t.completionAction != action) return;
    if (ivars->teardown.terminating()) {
        if (ivars->teardown.completed(t.pending))
            ivars->ioQueue->Wakeup(&ivars->teardown);
        return;
    }
    t.pending = false;
    --s.inFlight;
    const auto index = id->stream;
    if (status == kUSBHostReturnPipeStalled) {
        recordError(s, status);
        ResetPipe(index);
        return;
    }
    if (actualByteCount > s.config.slot_size) status = kIOReturnOverrun;
    if (status && status != kIOReturnUnderrun) {
        FailStream(index, status);
        return;
    }
    publish(s, t, actualByteCount, ivars->activeClient);
    auto result = submit(s, t);
    if (result == kUSBHostReturnPipeStalled) ResetPipe(index);
    else if (result) FailStream(index, result);
}
