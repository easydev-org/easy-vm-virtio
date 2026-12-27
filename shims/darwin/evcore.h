/*
 * IOKit kext shim (`org.easydev.evcore`) for the portable Rust virtio core.
 */
#ifndef EVCORE_H
#define EVCORE_H

#include <IOKit/IOService.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOMedia.h>
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/audio/IOAudioDevice.h>
#include <IOKit/audio/IOAudioEngine.h>
#include <IOKit/audio/IOAudioStream.h>
#include <IOKit/audio/IOAudioTypes.h>

struct EvHalCtx;
struct HalTable;
struct BarMap;

class Evcore : public IOService {
	OSDeclareDefaultStructors(Evcore)
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
};

/* virtio-blk: IOService bound to 1af4:1042 publishes an IOBlockStorageDevice nub. */
class EvIoBlkDriver : public IOService {
	OSDeclareDefaultStructors(EvIoBlkDriver)
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn readWrite(bool write, UInt64 block, UInt64 nblks, IOMemoryDescriptor *buffer);
	IOReturn flush();
	UInt64 blockCount() const { return fCapacity; }
	UInt32 blockSize() const { return fBlockSize; }
	bool isReadOnly() const { return false; }
private:
	EvHalCtx *fCtx;
	int fInst;
	UInt64 fCapacity;
	UInt32 fBlockSize;
	IOService *fDisk;
};

class EvIoBlkDisk : public IOBlockStorageDevice {
	OSDeclareDefaultStructors(EvIoBlkDisk)
public:
	bool initWithController(EvIoBlkDriver *controller);
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void free() APPLE_KEXT_OVERRIDE;
	virtual IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
	    IOStorageAttributes *attributes, IOStorageCompletion *completion) APPLE_KEXT_OVERRIDE;
	virtual IOReturn doSynchronize(UInt64 block, UInt64 nblks,
	    IOStorageSynchronizeOptions options = 0) APPLE_KEXT_OVERRIDE;
	virtual IOReturn doEjectMedia(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn doFormatMedia(UInt64 byteCapacity) APPLE_KEXT_OVERRIDE;
	virtual UInt32 doGetFormatCapacities(UInt64 *capacities,
	    UInt32 capacitiesMaxCount) const APPLE_KEXT_OVERRIDE;
	virtual char *getVendorString(void) APPLE_KEXT_OVERRIDE;
	virtual char *getProductString(void) APPLE_KEXT_OVERRIDE;
	virtual char *getRevisionString(void) APPLE_KEXT_OVERRIDE;
	virtual char *getAdditionalDeviceInfoString(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn reportBlockSize(UInt64 *blockSize) APPLE_KEXT_OVERRIDE;
	virtual IOReturn reportEjectability(bool *isEjectable) APPLE_KEXT_OVERRIDE;
	virtual IOReturn reportMaxValidBlock(UInt64 *maxBlock) APPLE_KEXT_OVERRIDE;
	virtual IOReturn reportMediaState(bool *mediaPresent, bool *changedState = 0) APPLE_KEXT_OVERRIDE;
	virtual IOReturn reportRemovability(bool *isRemovable) APPLE_KEXT_OVERRIDE;
	virtual IOReturn reportWriteProtection(bool *isWriteProtected) APPLE_KEXT_OVERRIDE;
private:
	EvIoBlkDriver *fController;
};

/* virtio-net: IOKit Ethernet controller bound to 1af4:1041. */
class EvIoNetDriver : public IOEthernetController {
	OSDeclareDefaultStructors(EvIoNetDriver)
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void free() APPLE_KEXT_OVERRIDE;
	virtual IOReturn enable(IONetworkInterface *interface) APPLE_KEXT_OVERRIDE;
	virtual IOReturn disable(IONetworkInterface *interface) APPLE_KEXT_OVERRIDE;
	virtual UInt32 outputPacket(mbuf_t m, void *param) APPLE_KEXT_OVERRIDE;
	virtual IOReturn getHardwareAddress(IOEthernetAddress *addr) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setPromiscuousMode(bool active) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setMulticastMode(bool active) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setMulticastList(IOEthernetAddress *addrs, UInt32 count) APPLE_KEXT_OVERRIDE;
	virtual const OSString *newVendorString() const APPLE_KEXT_OVERRIDE;
	virtual const OSString *newModelString() const APPLE_KEXT_OVERRIDE;
	virtual IOOutputQueue *createOutputQueue() APPLE_KEXT_OVERRIDE;
private:
	static void pollTimerAction(OSObject *owner, IOTimerEventSource *sender);
	void pollReceive();
	EvHalCtx *fCtx;
	int fInst;
	IOEthernetAddress fMAC;
	IOEthernetInterface *fInterface;
	IOWorkLoop *fWorkLoop;
	IOTimerEventSource *fTimer;
	bool fEnabled;
};

/* virtio-input: native IOHIKeyboard subclass bound to 1af4:1052. */
class EvKeyboard : public IOHIKeyboard {
	OSDeclareDefaultStructors(EvKeyboard)
public:
	virtual bool init(OSDictionary *dict) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void injectKey(unsigned adb, bool down);
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual const unsigned char *defaultKeymapOfLength(UInt32 *length) APPLE_KEXT_OVERRIDE;
	virtual UInt32 maxKeyCodes() APPLE_KEXT_OVERRIDE;
	virtual UInt32 deviceType() APPLE_KEXT_OVERRIDE;
	virtual UInt32 interfaceID() APPLE_KEXT_OVERRIDE;
	virtual IOHIDKind hidKind() APPLE_KEXT_OVERRIDE;
	void pollLoop();
	volatile bool fStop;
	thread_t fThread;
	bool fRunning;
};

struct EvIoGpuMode { uint16_t width, height; };

/* virtio-gpu: 2D linear framebuffer bound to 1af4:1050. */
class EvIoGpu : public IOFramebuffer {
	OSDeclareDefaultStructors(EvIoGpu)
public:
	virtual IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn enableController(void) APPLE_KEXT_OVERRIDE;
	virtual const char *getPixelFormats(void) APPLE_KEXT_OVERRIDE;
	virtual IOItemCount getDisplayModeCount(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn getDisplayModes(IODisplayModeID *allDisplayModes) APPLE_KEXT_OVERRIDE;
	virtual IOReturn getInformationForDisplayMode(IODisplayModeID displayMode,
	    IODisplayModeInformation *info) APPLE_KEXT_OVERRIDE;
	virtual UInt64 getPixelFormatsForDisplayMode(IODisplayModeID displayMode,
	    IOIndex depth) APPLE_KEXT_OVERRIDE;
	virtual IOReturn getPixelInformation(IODisplayModeID displayMode, IOIndex depth,
	    IOPixelAperture aperture, IOPixelInformation *info) APPLE_KEXT_OVERRIDE;
	virtual IOReturn getCurrentDisplayMode(IODisplayModeID *displayMode,
	    IOIndex *depth) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setDisplayMode(IODisplayModeID displayMode, IOIndex depth) APPLE_KEXT_OVERRIDE;
	virtual IOReturn getStartupDisplayMode(IODisplayModeID *displayMode, IOIndex *depth) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setStartupDisplayMode(IODisplayModeID displayMode, IOIndex depth) APPLE_KEXT_OVERRIDE;
	virtual IODeviceMemory *getApertureRange(IOPixelAperture aperture) APPLE_KEXT_OVERRIDE;
	virtual IODeviceMemory *getVRAMRange(void) APPLE_KEXT_OVERRIDE;
	virtual void hideCursor(void) APPLE_KEXT_OVERRIDE;
	virtual void showCursor(IOGPoint *cursorLoc, int frame) APPLE_KEXT_OVERRIDE;
	virtual void moveCursor(IOGPoint *cursorLoc, int frame) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setAttribute(IOSelect attribute, uintptr_t value) APPLE_KEXT_OVERRIDE;
	virtual IOReturn getAttribute(IOSelect attribute, uintptr_t *value) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setAttributeForConnection(IOIndex connectIndex, IOSelect attribute, uintptr_t value) APPLE_KEXT_OVERRIDE;
	virtual IOReturn getAttributeForConnection(IOIndex connectIndex, IOSelect attribute, uintptr_t *value) APPLE_KEXT_OVERRIDE;
	virtual void flushCursor(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerForInterruptType(IOSelect interruptType, IOFBInterruptProc proc, OSObject *target, void *ref, void **interruptRef) APPLE_KEXT_OVERRIDE;
	virtual IOReturn unregisterInterrupt(void *interruptRef) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setInterruptState(void *interruptRef, UInt32 state) APPLE_KEXT_OVERRIDE;
	virtual void getBoundingRect(IOGBounds **bounds) APPLE_KEXT_OVERRIDE;
	void flushTick(void);
	void vblTick(void);
	/* Re-create the 2D resource at width x height and switch scanout 0 to it.
	 * Called from setDisplayMode() and from the host-driven RPC SET_DISPLAY. */
	int resizeDisplay(uint32_t width, uint32_t height);
	void applyExternalResize(uint32_t width, uint32_t height);
	static void publishModes(EvIoGpu *gpu);
private:
	EvHalCtx *fCtx;
	uint32_t fWidth, fHeight, fStride;
	EvIoGpuMode fModes[16];
	uint32_t fModeCount, fModeID;
	IOFBInterruptProc fVblProc;
	OSObject *fVblTarget;
	void *fVblRef;
	uint64_t fPhys;
	bool fRunning;
	thread_t fFlushThread;
	volatile bool fFlushStop;
	volatile bool fModeChanging;
	uint64_t *fBandHash;
	uint8_t *fBandDirty;
	uint32_t fBandCount;
};


/* virtio-snd: IOAudioDevice/IOAudioEngine bound to 1af4:1059. */
class EvAudioEngine : public IOAudioEngine {
	OSDeclareDefaultStructors(EvAudioEngine)
public:
	virtual bool init(OSDictionary *properties) APPLE_KEXT_OVERRIDE;
	virtual bool initHardware(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void free() APPLE_KEXT_OVERRIDE;
	virtual IOReturn performAudioEngineStart() APPLE_KEXT_OVERRIDE;
	virtual IOReturn performAudioEngineStop() APPLE_KEXT_OVERRIDE;
	virtual UInt32 getCurrentSampleFrame() APPLE_KEXT_OVERRIDE;
	virtual IOReturn clipOutputSamples(const void *mixBuf, void *sampleBuf,
	    UInt32 firstSampleFrame, UInt32 numSampleFrames,
	    const IOAudioStreamFormat *streamFormat, IOAudioStream *audioStream) APPLE_KEXT_OVERRIDE;
	virtual IOReturn performFormatChange(IOAudioStream *audioStream,
	    const IOAudioStreamFormat *newFormat,
	    const IOAudioStreamFormatExtension *formatExtension,
	    const IOAudioSampleRate *newSampleRate) APPLE_KEXT_OVERRIDE;
	virtual IOReturn performFormatChange(IOAudioStream *audioStream,
	    const IOAudioStreamFormat *newFormat,
	    const IOAudioSampleRate *newSampleRate) APPLE_KEXT_OVERRIDE;
	void pollLoop();
	volatile bool fStop;
	volatile bool fRunning;
	thread_t fThread;
	IOAudioStream *fStream;
	void *fSampleBuf;
	UInt32 fSampleBufBytes;
	UInt32 fSampleFrames;
	UInt32 fPeriodFrames;
	volatile UInt32 fCurrentFrame;
	UInt32 fStreamId;
	bool fStarted;
};

class EvAudioDevice : public IOAudioDevice {
	OSDeclareDefaultStructors(EvAudioDevice)
public:
	virtual bool init(OSDictionary *properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void free() APPLE_KEXT_OVERRIDE;
	virtual bool initHardware(IOService *provider) APPLE_KEXT_OVERRIDE;
	EvAudioEngine *fEngine;
	EvHalCtx *fCtx;
	UInt32 fStreamId;
	bool fRunning;
};

#endif
