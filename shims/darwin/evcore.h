/*
 * IOKit kext shim (`org.easydev.evcore`) for the portable Rust virtio core.
 */
#ifndef EVCORE_H
#define EVCORE_H

#include <IOKit/IOService.h>

class Evcore : public IOService {
	OSDeclareDefaultStructors(Evcore)
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
};

#endif
