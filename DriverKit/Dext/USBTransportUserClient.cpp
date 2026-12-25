#include <DriverKit/DriverKit.h>
#include <DriverKit/IODataQueueDispatchSource.h>
#include "USBTransportDriver.h"
#include "USBTransportUserClient.h"
#include "USBDriverValidation.h"

#define super IOUserClient

struct USBTransportUserClient_IVars {
    USBTransportDriver *driver;
    IODispatchQueue *queue;
    IODispatchQueue *ioQueue;
    IODataQueueDispatchSource *dataQueue;
    USBDriverCompletionBatch batch;
    USBDriverExports<IOMemoryDescriptor> exports;
    OSAction *completionAction;
    bool opened;
    bool closed;
    uint64_t ownerId;
    bool started;
};

namespace {

uint64_t nextOwnerId;

void releaseResources(USBTransportUserClient_IVars *v) {
    OSSafeReleaseNULL(v->completionAction);
    if (v->dataQueue) {
        v->dataQueue->SetEnable(false);
        v->dataQueue->Cancel(^{});
        OSSafeReleaseNULL(v->dataQueue);
    }
    v->exports.clear();
    OSSafeReleaseNULL(v->ioQueue);
    OSSafeReleaseNULL(v->queue);
    OSSafeReleaseNULL(v->driver);
}

IOReturn validateArguments(uint64_t selector, IOUserClientMethodArguments *a, uint32_t &inputSize) {
    if (!a || a->version != kIOUserClientMethodArgumentsCurrentVersion || a->selector != selector ||
        ((a->completion != nullptr) != (selector == kUSBDriverSelRegisterCompletionAction)) ||
        (a->scalarInputCount && !a->scalarInput) ||
        (a->scalarOutputCount && !a->scalarOutput) || a->structureOutput ||
        (a->structureInput && a->structureInputDescriptor) ||
        a->structureOutputMaximumSize > UINT32_MAX) return kIOReturnBadArgument;
    uint64_t length = 0;
    if (a->structureInputDescriptor) {
        if (a->structureInputDescriptor->GetLength(&length) || !length || length > UINT32_MAX)
            return kIOReturnBadArgument;
    } else if (a->structureInput) {
        length = a->structureInput->getLength();
        if (!length || length > UINT32_MAX || !a->structureInput->getBytesNoCopy())
            return kIOReturnBadArgument;
    }
    inputSize = static_cast<uint32_t>(length);
    if (a->structureOutputDescriptor) {
        // DriverKit forbids returning OSData alongside an output descriptor.
        if (selector == kUSBDriverSelGetDescriptors) return kIOReturnBadArgument;
        if (a->structureOutputDescriptor->GetLength(&length) || !length ||
            length != a->structureOutputMaximumSize) return kIOReturnBadArgument;
    }
    const auto capacity = static_cast<uint32_t>(a->structureOutputMaximumSize);
    if (usb_driver_validate_method_call(selector, a->scalarInputCount, inputSize,
            a->scalarOutputCount, capacity) != kUSBDriverStatusOK)
        return kIOReturnBadArgument;
    return kIOReturnSuccess;
}

struct Mapping {
    IOMemoryMap *map = nullptr;
    ~Mapping() { OSSafeReleaseNULL(map); }

    void *address(IOMemoryDescriptor *descriptor, uint64_t size, uint64_t options) {
        if (descriptor->CreateMapping(options, 0, 0, size, 0, &map) || !map ||
            map->GetLength() < size) return nullptr;
        return reinterpret_cast<void *>(map->GetAddress());
    }
};

IOReturn readInput(IOUserClientMethodArguments *a, void *dest, uint32_t size) {
    if (!a->structureInput && !a->structureInputDescriptor) return kIOReturnBadArgument;
    Mapping mapping;
    const void *input = a->structureInput ? a->structureInput->getBytesNoCopy() :
        mapping.address(a->structureInputDescriptor, size, kIOMemoryMapReadOnly);
    if (!input) return kIOReturnBadArgument;
    memcpy(dest, input, size);
    return kIOReturnSuccess;
}

IOReturn writeOutput(IOUserClientMethodArguments *a, const void *data, uint32_t size) {
    if (size > a->structureOutputMaximumSize) return kIOReturnNoSpace;
    if (a->structureOutputDescriptor) {
        Mapping mapping;
        auto *output = mapping.address(a->structureOutputDescriptor, a->structureOutputMaximumSize, 0);
        if (!output) return kIOReturnBadArgument;
        memcpy(output, data, size);
        return kIOReturnSuccess;
    }
    return usb_driver_set_output(a->structureOutput, data, size) ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn dequeueCompletions(USBTransportUserClient_IVars *v, IOUserClientMethodArguments *arguments) {
    if (!v->opened) return kIOReturnNotPermitted;
    auto &batch = v->batch;
    // Keep a drained batch until the caller's output buffer accepts it.
    if (!batch.count) {
        while (batch.count < kUSBDriverMaxCompletionBatch) {
            __block USBDriverCompletionRecord record{};
            __block bool validSize = false;
            auto status = v->dataQueue->Dequeue(^(const void *bytes, size_t size) {
                validSize = size == sizeof(record);
                if (validSize) memcpy(&record, bytes, size);
            });
            if (status == kIOReturnUnderrun) break;
            if (status) return status;
            if (!validSize) return kIOReturnBadMessageID;
            if (!record.generation) continue;
            if (!usb_driver_valid_completion(&record)) return kIOReturnBadMessageID;
            batch.records[batch.count++] = record;
        }
    }
    if (!batch.count && v->closed) return kIOReturnOffline;
    auto status = writeOutput(arguments, &batch, sizeof(batch));
    if (!status) batch = {};
    return status;
}

IOReturn controlTransfer(USBTransportUserClient_IVars *v, IOUserClientMethodArguments *a,
                         uint32_t inputSize) {
    struct {
        USBDriverControlRequest request;
        uint8_t payload[kUSBDriverMaxControlPayload];
    } input{};
    if (inputSize < sizeof(input.request) || inputSize > sizeof(input)) return kIOReturnBadArgument;
    auto result = readInput(a, &input, inputSize);
    if (result) return result;
    auto *request = &input.request;
    auto *payload = input.payload;
    return v->ioQueue->RunAction(^IOReturn {
        if (!v->driver->IsSessionOwner(v->ownerId)) return kIOReturnNotPermitted;
        return v->driver->SubmitControlTransfer(request, payload, inputSize - sizeof(*request));
    });
}

} // namespace

bool USBTransportUserClient::init() {
    if (!super::init()) return false;
    ivars = IONewZero(USBTransportUserClient_IVars, 1);
    return ivars != nullptr;
}

void USBTransportUserClient::free() {
    IOSafeDeleteNULL(ivars, USBTransportUserClient_IVars, 1);
    super::free();
}

kern_return_t USBTransportUserClient::Start_Impl(IOService *provider) {
    auto result = Start(provider, SUPERDISPATCH);
    if (result) return result;
    auto *driver = OSDynamicCast(USBTransportDriver, provider);
    if (!driver) return kIOReturnBadArgument;
    driver->retain();
    ivars->driver = driver;
    do {
        ivars->ownerId = __atomic_add_fetch(&nextOwnerId, 1, __ATOMIC_RELAXED);
    } while (!ivars->ownerId);
    result = IODispatchQueue::Create("USBTransportClientQueue", 0, 0, &ivars->queue);
    if (!result) result = SetDispatchQueue(kIOUserClientQueueNameExternalMethod, ivars->queue);
    if (!result) result = driver->CopyDispatchQueue("USBTransportIOQueue", &ivars->ioQueue);
    const auto entrySize = sizeof(USBDriverCompletionRecord) +
                           IODataQueueDispatchSource::GetDataQueueEntryHeaderSize();
    const auto bytes = (kUSBDriverCompletionCapacity + kUSBDriverMaxStreams + 1) * entrySize;
    if (!result) result = IODataQueueDispatchSource::Create(bytes, ivars->queue, &ivars->dataQueue);
    if (!result) result = ivars->dataQueue->SetEnable(true);
    ivars->started = !result;
    if (result) releaseResources(ivars);
    return result;
}

kern_return_t USBTransportUserClient::Stop_Impl(IOService *provider) {
    if (ivars->started) {
        ivars->ioQueue->DispatchSync(^{
            Disconnect();
            ivars->driver->ForceReleaseSession(ivars->ownerId);
            ivars->started = false;
        });
    }
    releaseResources(ivars);
    return Stop(provider, SUPERDISPATCH);
}

uint64_t USBTransportUserClient::OwnerId() {
    return ivars->ownerId;
}

kern_return_t USBTransportUserClient::ExternalMethod(uint64_t selector,
        IOUserClientMethodArguments *arguments, const IOUserClientMethodDispatch *, OSObject *, void *) {
    if (!ivars->started) return kIOReturnNotAttached;
    if (selector >= kUSBDriverSelectorCount) return kIOReturnUnsupported;
    uint32_t inputSize = 0;
    auto result = validateArguments(selector, arguments, inputSize);
    if (result) return result;
    USBDriverMethodSpec spec{};
    usb_driver_get_method_spec(selector, &spec);
    const IOUserClientMethodDispatch dispatch{nullptr, selector == kUSBDriverSelRegisterCompletionAction,
        spec.scalar_in_count, spec.struct_in_size, spec.scalar_out_count, spec.struct_out_size};
    result = super::ExternalMethod(selector, arguments, &dispatch, this, nullptr);
    if (result != kIOReturnNoCompletion) return result;
    if (selector == kUSBDriverSelControlTransfer)
        return controlTransfer(ivars, arguments, inputSize);

    if (selector == kUSBDriverSelReadControlResult) {
        return ivars->ioQueue->RunAction(^IOReturn {
            if (!ivars->driver->IsSessionOwner(ivars->ownerId)) return kIOReturnNotPermitted;
            return usb_driver_deliver_control_result(ivars->driver, [&](const auto &response) {
                return writeOutput(arguments, &response, sizeof(response));
            });
        });
    }

    USBDriverStreamConfig config{};
    if (selector == kUSBDriverSelConfigureStream) {
        result = readInput(arguments, &config, sizeof(config));
        if (result) return result;
    }
    const uint64_t scalar = arguments->scalarInputCount ? arguments->scalarInput[0] : 0;
    if (selector >= kUSBDriverSelStartStream && selector <= kUSBDriverSelGetStats &&
        scalar >= kUSBDriverMaxStreams)
        return kIOReturnBadArgument;
    const auto value = static_cast<uint32_t>(scalar);
    const auto capacity = static_cast<uint32_t>(arguments->structureOutputMaximumSize);
    auto *driver = ivars->driver;
    const auto owner = ivars->ownerId;
    __block USBDriverDeviceInfo info{};
    __block USBDriverStreamStats stats{};
    uint8_t descriptors[kUSBDriverMaxEndpoints * sizeof(USBDriverEndpointDescriptorInfo)];
    auto *bytes = descriptors;
    __block uint32_t written = 0;
    result = ivars->ioQueue->RunAction(^IOReturn {
        if (selector == kUSBDriverSelOpenSession) {
            if (ivars->closed) return kIOReturnNotOpen;
            if (scalar > UINT32_MAX || usb_driver_validate_protocol_version(value) != kUSBDriverStatusOK)
                return kIOReturnUnsupported;
            auto status = driver->AcquireSession(this);
            if (!status) ivars->opened = true;
            return status;
        }
        if (selector == kUSBDriverSelDequeueCompletions) return dequeueCompletions(ivars, arguments);
        if (!driver->IsSessionOwner(owner)) return kIOReturnNotPermitted;
        switch (selector) {
            case kUSBDriverSelGetDeviceInfo: return driver->GetDeviceInfo(&info);
            case kUSBDriverSelGetDescriptors: return driver->GetDescriptors(bytes, capacity, &written);
            case kUSBDriverSelRegisterCompletionAction:
                arguments->completion->retain();
                OSSafeReleaseNULL(ivars->completionAction);
                ivars->completionAction = arguments->completion;
                return kIOReturnSuccess;
            case kUSBDriverSelCancelControlTransfer: return driver->CancelControlTransfer(scalar);
            case kUSBDriverSelCloseSession:
                ivars->opened = false;
                Disconnect();
                return driver->ReleaseSession(owner);
            case kUSBDriverSelConfigureStream: return driver->ConfigureStream(&config);
            case kUSBDriverSelStartStream:
                if (!ivars->completionAction) return kIOReturnNotReady;
                if (ivars->dataQueue->CanEnqueueData(sizeof(USBDriverCompletionRecord), kUSBDriverMaxStreams))
                    return kIOReturnNoSpace;
                return driver->StartStream(value, arguments->scalarOutput);
            case kUSBDriverSelStopStream: return driver->StopStream(value);
            case kUSBDriverSelResetPipe: return driver->ResetPipe(value);
            case kUSBDriverSelGetStats: return driver->GetStreamStats(value, &stats);
            default: return kIOReturnUnsupported;
        }
    });
    if (result) return result;
    switch (selector) {
        case kUSBDriverSelGetDeviceInfo: return writeOutput(arguments, &info, sizeof(info));
        case kUSBDriverSelGetDescriptors: return writeOutput(arguments, descriptors, written);
        case kUSBDriverSelGetStats: return writeOutput(arguments, &stats, sizeof(stats));
        default: return kIOReturnSuccess;
    }
}

kern_return_t USBTransportUserClient::CopyClientMemoryForType_Impl(uint64_t type, uint64_t *options,
                                                                  IOMemoryDescriptor **memory) {
    if (!options || !memory) return kIOReturnBadArgument;
    *options = 0;
    *memory = nullptr;
    if (!ivars->started) return kIOReturnNotAttached;
    uint32_t index = 0;
    if (usb_driver_validate_memory_type(type, &index) != kUSBDriverStatusOK)
        return kIOReturnBadArgument;
    return ivars->ioQueue->RunAction(^IOReturn {
        return ivars->exports.lookup(index, memory, [&](IOMemoryDescriptor **descriptor) -> IOReturn {
            if (!ivars->driver->IsSessionOwner(ivars->ownerId)) return kIOReturnNotPermitted;
            return ivars->driver->CopyStreamRingMemory(index, descriptor);
        });
    });
}

void USBTransportUserClient::Disconnect() {
    ivars->closed = true;
    if (ivars->completionAction) {
        AsyncCompletion(ivars->completionAction, kIOReturnOffline, nullptr, 0);
        OSSafeReleaseNULL(ivars->completionAction);
    }
}

bool USBTransportUserClient::EmitCompletion(USBDriverRingHeader *ring, USBDriverCompletionRecord *record) {
    // Leave room for one terminal record per stream, including during wake recovery.
    if (ring && ivars->dataQueue->CanEnqueueData(sizeof(*record), kUSBDriverMaxStreams + 1))
        return false;
    auto status = ivars->dataQueue->Enqueue(sizeof(*record), ^(void *data, size_t) {
        if (ring && usb_driver_ring_producer_commit(ring, &record->sequence) != kUSBDriverStatusOK) {
            // A corrupted ring cannot be published. Consumers skip generation zero.
            record->generation = 0;
        }
        memcpy(data, record, sizeof(*record));
    });
    if (status) return false;
    if (ivars->completionAction) AsyncCompletion(ivars->completionAction, kIOReturnSuccess, nullptr, 0);
    return record->generation != 0;
}
