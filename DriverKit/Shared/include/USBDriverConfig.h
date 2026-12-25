#pragma once

#ifndef kUSBDriverVendorID
#define kUSBDriverVendorID 0x8086u
#endif
#ifndef kUSBDriverProductID
#define kUSBDriverProductID 0x0B3Au
#endif
#ifndef kUSBDriverProbeScore
#define kUSBDriverProbeScore 100000u
#endif
#ifndef kUSBDriverHostBundleID
#define kUSBDriverHostBundleID "com.d435avsr.usbhost"
#endif
#ifndef kUSBDriverDextBundleID
#define kUSBDriverDextBundleID "com.d435avsr.usbhost.driver"
#endif
#ifndef kUSBDriverServiceClassName
#define kUSBDriverServiceClassName "USBTransportDriver"
#endif
#ifndef kUSBDriverUserClientClassName
#define kUSBDriverUserClientClassName "USBTransportUserClient"
#endif
#ifndef kUSBDriverProtocolVersion
#define kUSBDriverProtocolVersion 4u
#endif

#ifndef kUSBDriverMaxInterfaces
#define kUSBDriverMaxInterfaces 16u
#endif
#ifndef kUSBDriverMaxEndpoints
#define kUSBDriverMaxEndpoints 32u
#endif
#ifndef kUSBDriverMaxStreams
#define kUSBDriverMaxStreams 8u
#endif
#ifndef kUSBDriverMaxControlPayload
#define kUSBDriverMaxControlPayload 4096u
#endif
#ifndef kUSBDriverMaxRingSlots
#define kUSBDriverMaxRingSlots 256u
#endif
#ifndef kUSBDriverMinRingSlots
#define kUSBDriverMinRingSlots 2u
#endif
#ifndef kUSBDriverMaxSlotSize
#define kUSBDriverMaxSlotSize 8388608u
#endif
#ifndef kUSBDriverMaxRingBytes
#define kUSBDriverMaxRingBytes 67108864u
#endif
#ifndef kUSBDriverMaxDescriptorDumpBytes
#define kUSBDriverMaxDescriptorDumpBytes 4096u
#endif
#ifndef kUSBDriverMaxInFlightTransfers
#define kUSBDriverMaxInFlightTransfers 16u
#endif
