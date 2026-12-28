/* evio_blk.c - Windows StorPort miniport for the virtio-blk modern PCI function
 * (1af4:1042, revision 1), driving the shared Rust virtio-blk core.
 */
#include <ntddk.h>
#include <storport.h>

#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>

#include "evio_blk_hw.h"

#define EVIO_BLK_DEVICE_ID  0x1042
#define EVIO_BLK_VENDOR_ID  0x1AF4

static BOOLEAN evio_blk_ctl_created;


/* Optional COM1 trace (0x3F8) for boot diagnostics; enable with -DEVIO_BLK_TRACE. */
#ifdef EVIO_BLK_TRACE
static void ev_blk_trace(const char *s)
{
    while (*s) {
        int guard = 200000;
        while ((__inbyte(0x3FD) & 0x20) == 0 && --guard > 0) { }
        __outbyte(0x3F8, (unsigned char)*s++);
    }
}
static void ev_blk_trace_hex(unsigned long long v, int digits)
{
    static const char hx[] = "0123456789abcdef";
    char b[16];
    int i;
    for (i = 0; i < digits; i++) b[i] = hx[(v >> ((digits - 1 - i) * 4)) & 0xf];
    b[digits] = 0;
    ev_blk_trace(b);
}
#else
static void ev_blk_trace(const char *s) { (void)s; }
static void ev_blk_trace_hex(unsigned long long v, int digits) { (void)v; (void)digits; }
#endif

/* ---- SCSI command handling ---- */

static void put_be32(UCHAR *p, uint32_t v)
{
    p[0] = (UCHAR)(v >> 24); p[1] = (UCHAR)(v >> 16);
    p[2] = (UCHAR)(v >> 8);  p[3] = (UCHAR)v;
}

static void put_be64(UCHAR *p, uint64_t v)
{
    put_be32(p, (uint32_t)(v >> 32));
    put_be32(p + 4, (uint32_t)v);
}

static uint32_t get_be32(const UCHAR *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint64_t get_be64(const UCHAR *p)
{
    return ((uint64_t)get_be32(p) << 32) | get_be32(p + 4);
}

static VOID evio_blk_complete(PEVIO_BLK_ADAPTER a, PSCSI_REQUEST_BLOCK srb, UCHAR status, UCHAR scsi_status, ULONG xfer)
{
    srb->SrbStatus = status;
    srb->ScsiStatus = scsi_status;
    if (xfer != (ULONG)-1)
        srb->DataTransferLength = xfer;
    StorPortNotification(RequestComplete, a->StorExt, srb);
}

static UCHAR ev_srb_function(PSCSI_REQUEST_BLOCK srb)
{
    return srb->Function;
}

static BOOLEAN evio_blk_startio(PEVIO_BLK_ADAPTER a, PSCSI_REQUEST_BLOCK srb)
{
    PUCHAR cdb;
    UCHAR op;

    ev_blk_trace("evio-blk srb fn=");
    ev_blk_trace_hex((unsigned)ev_srb_function(srb), 2);
    ev_blk_trace("\\r\\n");
    if (ev_srb_function(srb) != SRB_FUNCTION_EXECUTE_SCSI) {
        UCHAR f = ev_srb_function(srb);
        if (f == SRB_FUNCTION_PNP) {
            PSCSI_PNP_REQUEST_BLOCK ps = (PSCSI_PNP_REQUEST_BLOCK)srb;
            ev_blk_trace("evio-blk PNP sub=");
            ev_blk_trace_hex((unsigned)ps->PnPSubFunction, 2);
            ev_blk_trace(" action=");
            ev_blk_trace_hex((unsigned)ps->PnPAction, 8);
            ev_blk_trace(" dlen=");
            ev_blk_trace_hex((unsigned)ps->DataTransferLength, 8);
            ev_blk_trace("\\r\\n");
            if (ps->PnPAction == StorQueryCapabilities && ps->DataBuffer && ps->DataTransferLength >= sizeof(STOR_DEVICE_CAPABILITIES)) {
                STOR_DEVICE_CAPABILITIES *cap = (STOR_DEVICE_CAPABILITIES *)ps->DataBuffer;
                memset(cap, 0, sizeof(*cap));
                cap->Version = 0;
                cap->Removable = 1;
                cap->SurpriseRemovalOK = 1;
                ps->DataTransferLength = sizeof(STOR_DEVICE_CAPABILITIES);
            }
            srb->SrbStatus = SRB_STATUS_SUCCESS;
            StorPortNotification(RequestComplete, a->StorExt, srb);
            ev_blk_trace("evio-blk PNP completed\\r\\n");
            return TRUE;
        }
        if (f == SRB_FUNCTION_RESET_BUS || f == SRB_FUNCTION_RESET_DEVICE ||
            f == SRB_FUNCTION_POWER ||
            f == SRB_FUNCTION_QUIESCE_DEVICE || f == SRB_FUNCTION_REMOVE_DEVICE ||
            f == SRB_FUNCTION_FLUSH || f == SRB_FUNCTION_SHUTDOWN ||
            f == SRB_FUNCTION_FLUSH_QUEUE || f == SRB_FUNCTION_LOCK_QUEUE ||
            f == SRB_FUNCTION_UNLOCK_QUEUE || f == SRB_FUNCTION_ABORT_COMMAND ||
            f == SRB_FUNCTION_TERMINATE_IO || f == SRB_FUNCTION_RESET_LOGICAL_UNIT) {
            srb->SrbStatus = SRB_STATUS_SUCCESS;
            StorPortNotification(RequestComplete, a->StorExt, srb);
            return TRUE;
        }
        srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        StorPortNotification(RequestComplete, a->StorExt, srb);
        return TRUE;
    }

    ev_blk_trace("evio-blk startio fn=");
    ev_blk_trace_hex((unsigned)ev_srb_function(srb), 2);
    ev_blk_trace(" lun=");
    ev_blk_trace_hex((unsigned)srb->Lun, 2);
    ev_blk_trace("\\r\\n");
    if (srb->CdbLength == 0)
        srb->CdbLength = 10;
    cdb = srb->Cdb;
    ev_blk_trace("evio-blk startio op=");
    ev_blk_trace_hex((unsigned)cdb[0], 2);
    ev_blk_trace(" ready=");
    ev_blk_trace(a->ready ? "1\\r\\n" : "0\\r\\n");
    /* Full opcode: READ/WRITE(10) are 0x28/0x2A, READ16/WRITE16 0x88/0x8A, REPORT LUNS 0xA0.
     * Masking with 0x1f (group-code bits) mis-dispatched them to the wrong handlers. */
    op = (UCHAR)cdb[0];

    if (!a->ready) {
        evio_blk_complete(a, srb, SRB_STATUS_NO_DEVICE, SCSISTAT_GOOD, 0);
        return TRUE;
    }
    {
        UINT32 lun = (UINT32)srb->Lun;
        UINT64 lun_sectors = 0;
        UINT8 lun_ro = 0;
        if (lun >= EVIO_BLK_MAX_LUNS || !evio_blk_hw_lun_present(a, lun, &lun_sectors, &lun_ro)) {
            if (op != SCSIOP_REPORT_LUNS) {
                evio_blk_complete(a, srb, SRB_STATUS_INVALID_LUN, SCSISTAT_GOOD, 0);
                return TRUE;
            }
        }
    }

    switch (op) {
    case SCSIOP_TEST_UNIT_READY:
        evio_blk_complete(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
        return TRUE;

    case SCSIOP_INQUIRY: {
        UCHAR *buf = (UCHAR *)srb->DataBuffer;
        ULONG need = srb->DataTransferLength;
        UCHAR inq[36];
        /* EVPD (cdb[1] & 1): page code = cdb[2]. Windows storage stack queries
         * 0x00 (supported pages), 0x80 (unit serial), 0x83 (device identification);
         * answering with the standard INQUIRY data confuses device enumeration. */
        if ((cdb[1] & 1) != 0) {
            UCHAR page = cdb[2];
            UCHAR evpd[64];
            ULONG elen = 0;
            memset(evpd, 0, sizeof(evpd));
            if (page == 0x00) {
                evpd[0] = 0x00; evpd[1] = 0x00; evpd[3] = 3;
                evpd[4] = 0x00; evpd[5] = 0x80; evpd[6] = 0x83;
                elen = 7;
            } else if (page == 0x80) {
                static const char ser[] = "EVIO-BLK-0001";
                ULONG sl = (ULONG)(sizeof(ser) - 1);
                evpd[0] = 0x00; evpd[1] = 0x80; evpd[3] = (UCHAR)sl;
                RtlCopyMemory(evpd + 4, ser, sl);
                elen = 4 + sl;
            } else if (page == 0x83) {
                /* one identification descriptor: type 1 (T10 vendor) */
                static const char idv[] = "EasyHyp evio-blk-0001";
                ULONG il = (ULONG)(sizeof(idv) - 1);
                ULONG dl = 4 + il;
                evpd[0] = 0x00; evpd[1] = 0x83;
                evpd[2] = (UCHAR)((dl >> 8) & 0xff); evpd[3] = (UCHAR)(dl & 0xff);
                evpd[4] = 0x01; evpd[5] = 0x01; evpd[6] = 0x00; evpd[7] = (UCHAR)il;
                RtlCopyMemory(evpd + 8, idv, il);
                elen = 4 + dl;
            } else {
                evio_blk_complete(a, srb, SRB_STATUS_ERROR, SCSISTAT_CHECK_CONDITION, 0);
                return TRUE;
            }
            if (buf == NULL || need == 0) {
                evio_blk_complete(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
                return TRUE;
            }
            if (need > elen) need = elen;
            RtlCopyMemory(buf, evpd, need);
            evio_blk_complete(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, need);
            return TRUE;
        }
        memset(inq, 0, sizeof(inq));
        inq[0] = 0x00; /* direct-access block device */
        inq[1] = 0x00; /* non-removable */
        inq[2] = 0x05; /* SPC-3 */
        inq[3] = 0x02;
        inq[4] = 31;   /* additional length */
        memcpy(&inq[8],  "EasyHyp ", 8);
        memcpy(&inq[16], "evio-blk        ", 16);
        memcpy(&inq[32], "1.0 ", 4);
        if (buf == NULL || need == 0) {
            evio_blk_complete(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
            return TRUE;
        }
        if (need > sizeof(inq)) need = sizeof(inq);
        RtlCopyMemory(buf, inq, need);
        evio_blk_complete(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, need);
        return TRUE;
    }

    case SCSIOP_REPORT_LUNS: {
        UCHAR *buf = (UCHAR *)srb->DataBuffer;
        ULONG need = srb->DataTransferLength;
        UINT32 i, n = 0;
        UCHAR out[8 + EVIO_BLK_MAX_LUNS * 8];
        memset(out, 0, sizeof(out));
        for (i = 0; i < EVIO_BLK_MAX_LUNS; i++) {
            if (evio_blk_hw_lun_present(a, i, NULL, NULL)) {
                /* single-level LUN: byte 0 = 0, byte 1 = LUN number */
                out[8 + n * 8 + 1] = (UCHAR)i;
                n++;
            }
        }
        put_be32(out, n * 8);
        if (buf == NULL || need == 0) {
            evio_blk_complete(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
            return TRUE;
        }
        if (need > 8 + n * 8) need = 8 + n * 8;
        RtlCopyMemory(buf, out, need);
        evio_blk_complete(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, need);
        return TRUE;
    }

    case SCSIOP_READ_CAPACITY: {
        UCHAR cap[8];
        UCHAR *buf = (UCHAR *)srb->DataBuffer;
        UINT64 lun_sectors = a->capacity_sectors;
        uint64_t last;
        (void)evio_blk_hw_lun_present(a, (UINT32)srb->Lun, &lun_sectors, NULL);
        last = lun_sectors ? lun_sectors - 1 : 0;
        if (buf == NULL || srb->DataTransferLength < 8) {
            evio_blk_complete(a, srb, SRB_STATUS_DATA_OVERRUN, SCSISTAT_GOOD, 0);
            return TRUE;
        }
        put_be32(cap, (uint32_t)(last > 0xffffffffULL ? 0xffffffffu : last));
        put_be32(cap + 4, a->sector_size);
        RtlCopyMemory(buf, cap, 8);
        evio_blk_complete(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 8);
        return TRUE;
    }

    case SCSIOP_SERVICE_ACTION_IN16: {
        UCHAR *buf = (UCHAR *)srb->DataBuffer;
        uint32_t sa = get_be32(cdb + 0) & 0x1f;
        if (sa != 0x10) {
            evio_blk_complete(a, srb, SRB_STATUS_INVALID_REQUEST, SCSISTAT_GOOD, 0);
            return TRUE;
        }
        if (buf == NULL || srb->DataTransferLength < 32) {
            evio_blk_complete(a, srb, SRB_STATUS_DATA_OVERRUN, SCSISTAT_GOOD, 0);
            return TRUE;
        }
        memset(buf, 0, 32);
        {
            UINT64 lun_sectors = a->capacity_sectors;
            (void)evio_blk_hw_lun_present(a, (UINT32)srb->Lun, &lun_sectors, NULL);
            put_be64(buf, lun_sectors ? lun_sectors - 1 : 0);
        }
        put_be32(buf + 8, a->sector_size);
        evio_blk_complete(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 32);
        return TRUE;
    }

    case SCSIOP_MODE_SENSE:
    case SCSIOP_MODE_SENSE10: {
        UCHAR *buf = (UCHAR *)srb->DataBuffer;
        ULONG need = srb->DataTransferLength;
        UCHAR page = (UCHAR)(cdb[2] & 0x3f);
        UCHAR m[12];
        memset(m, 0, sizeof(m));
        if (buf == NULL || need == 0) {
            evio_blk_complete(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
            return TRUE;
        }
        if (op == SCSIOP_MODE_SENSE && page == 0x3c) {
            /* Return a short cache-pages block: WCE on. */
            UCHAR page3c[28];
            memset(page3c, 0, sizeof(page3c));
            page3c[0] = 0x1f;
            page3c[1] = 0x00;
            page3c[2] = 0x3c;
            page3c[3] = 0x02;
            page3c[4] = 0x01;
            if (need > 27) need = 27;
            RtlCopyMemory(buf, page3c, need);
            evio_blk_complete(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, need);
            return TRUE;
        }
        m[0] = (op == SCSIOP_MODE_SENSE) ? 7 : 6;
        m[1] = 0;
        m[2] = 0;
        m[3] = 0;
        if (need > (op == SCSIOP_MODE_SENSE ? 4u : 8u))
            need = (op == SCSIOP_MODE_SENSE ? 4u : 8u);
        RtlCopyMemory(buf, (op == SCSIOP_MODE_SENSE) ? m : m + 4, need);
        evio_blk_complete(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, need);
        return TRUE;
    }

    case SCSIOP_REQUEST_SENSE: {
        UCHAR *buf = (UCHAR *)srb->DataBuffer;
        ULONG need = srb->DataTransferLength;
        UCHAR sense[18];
        memset(sense, 0, sizeof(sense));
        sense[0] = 0x70;
        sense[7] = 10;
        if (need > 18) need = 18;
        if (buf && need) RtlCopyMemory(buf, sense, need);
        evio_blk_complete(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, need);
        return TRUE;
    }

    case SCSIOP_READ: {
        uint64_t lba = get_be32(cdb + 2);
        uint32_t n = ((uint32_t)cdb[7] << 8) | cdb[8];

        ULONG bytes = n * a->sector_size;
        if (bytes > srb->DataTransferLength) bytes = srb->DataTransferLength;
        if (!evio_blk_hw_read_lun(a, (UINT32)srb->Lun, lba, srb->DataBuffer, bytes)) {
            evio_blk_complete(a, srb, SRB_STATUS_ERROR, SCSISTAT_CHECK_CONDITION, 0);
            return TRUE;
        }
        evio_blk_complete(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, bytes);
        return TRUE;
    }

    case SCSIOP_READ16: {
        uint64_t lba = get_be64(cdb + 2);
        uint32_t n = get_be32(cdb + 10);
        ULONG bytes = n * a->sector_size;
        if (bytes > srb->DataTransferLength) bytes = srb->DataTransferLength;
        if (!evio_blk_hw_read_lun(a, (UINT32)srb->Lun, lba, srb->DataBuffer, bytes)) {
            evio_blk_complete(a, srb, SRB_STATUS_ERROR, SCSISTAT_CHECK_CONDITION, 0);
            return TRUE;
        }
        evio_blk_complete(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, bytes);
        return TRUE;
    }

    case SCSIOP_WRITE: {
        uint64_t lba = get_be32(cdb + 2);
        uint32_t n = ((uint32_t)cdb[7] << 8) | cdb[8];
        ULONG bytes = n * a->sector_size;
        if (bytes > srb->DataTransferLength) bytes = srb->DataTransferLength;
        if (!evio_blk_hw_write_lun(a, (UINT32)srb->Lun, lba, srb->DataBuffer, bytes)) {
            evio_blk_complete(a, srb, SRB_STATUS_ERROR, SCSISTAT_CHECK_CONDITION, 0);
            return TRUE;
        }
        evio_blk_complete(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, bytes);
        return TRUE;
    }

    case SCSIOP_WRITE16: {
        uint64_t lba = get_be64(cdb + 2);
        uint32_t n = get_be32(cdb + 10);
        ULONG bytes = n * a->sector_size;
        if (bytes > srb->DataTransferLength) bytes = srb->DataTransferLength;
        if (!evio_blk_hw_write_lun(a, (UINT32)srb->Lun, lba, srb->DataBuffer, bytes)) {
            evio_blk_complete(a, srb, SRB_STATUS_ERROR, SCSISTAT_CHECK_CONDITION, 0);
            return TRUE;
        }
        evio_blk_complete(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, bytes);
        return TRUE;
    }

    case SCSIOP_SYNCHRONIZE_CACHE:
    case SCSIOP_SYNCHRONIZE_CACHE16:
        if (!evio_blk_hw_flush_lun(a, (UINT32)srb->Lun)) {
            evio_blk_complete(a, srb, SRB_STATUS_ERROR, SCSISTAT_CHECK_CONDITION, 0);
            return TRUE;
        }
        evio_blk_complete(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
        return TRUE;

    case SCSIOP_START_STOP_UNIT:
        evio_blk_complete(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
        return TRUE;

    default:
        evio_blk_complete(a, srb, SRB_STATUS_INVALID_REQUEST, SCSISTAT_GOOD, 0);
        return TRUE;
    }
}

/* ---- StorPort entry points ---- */

static ULONG sBus, sSlot;

static BOOLEAN evio_blk_hw_initialize(PVOID DeviceExtension)
{
    PEVIO_BLK_ADAPTER a = (PEVIO_BLK_ADAPTER)DeviceExtension;
    ev_blk_trace("evio-blk hw_initialize\\r\\n");
    if (!NT_SUCCESS(evio_blk_hw_start(a, DeviceExtension, sBus, sSlot)))
        return FALSE;
    /* Create the control device (\\Device\\EvioBlkCtl) once the adapter is really initialised
     * (HwInitialize runs at PASSIVE_LEVEL); it lives on its own driver object via IoCreateDriver. */
    if (!evio_blk_ctl_created) {
        evio_blk_ctl_created = 1;
        evio_blk_ctl_create(NULL);
    }
    return TRUE;
}

static BOOLEAN evio_blk_hw_startio(PVOID DeviceExtension, PSCSI_REQUEST_BLOCK Srb)
{
    PEVIO_BLK_ADAPTER a = (PEVIO_BLK_ADAPTER)DeviceExtension;
    ev_blk_trace("evio-blk startio\\r\\n");
    /* StorPort can send SRB_FUNCTION_PNP through HwStartIo before HwInitialize runs (e.g. on
     * first boot after installing a new boot-start driver). StorPortNotification(RequestComplete)
     * needs a valid HwDeviceExtension, so bind it here before completing any SRB. */
    if (a)
        a->StorExt = DeviceExtension;
    return evio_blk_startio(a, Srb);
}

static BOOLEAN evio_blk_hw_reset_bus(PVOID DeviceExtension, ULONG PathId)
{
    (void)DeviceExtension; (void)PathId;
    ev_blk_trace("evio-blk reset_bus\\r\\n");
    return TRUE;
}

static VOID evio_blk_hw_dma_started(PVOID DeviceExtension) { (void)DeviceExtension; ev_blk_trace("evio-blk dma_started\\r\\n"); }

/* The driver polls the virtqueue (no INTx/MSI-X completion IRQ), but StorPort requires a
 * non-NULL HwInterrupt for a non-virtual miniport; without one the adapter is torn down
 * (StorRemoveDevice) right after HwFindAdapter and HwInitialize is never called. */
static BOOLEAN evio_blk_hw_interrupt(PVOID DeviceExtension)
{
    (void)DeviceExtension;
    return TRUE;
}

static BOOLEAN evio_blk_hw_ms_interrupt(PVOID DeviceExtension, ULONG MessageId)
{
    (void)DeviceExtension; (void)MessageId;
    return TRUE;
}

/* HwBuildIo is required with StorSynchronizeFullDuplex; all SRB processing is done in
 * HwStartIo at DISPATCH_LEVEL, so BuildIo just accepts the SRB. */
static BOOLEAN evio_blk_hw_buildio(PVOID DeviceExtension, PSCSI_REQUEST_BLOCK Srb)
{
    (void)DeviceExtension; (void)Srb;
    return TRUE;
}

static BOOLEAN evio_blk_hw_adapter_state(PVOID DeviceExtension, PVOID Context, BOOLEAN SaveState)
{
    (void)DeviceExtension; (void)Context; (void)SaveState;
    ev_blk_trace("evio-blk adapter_state\\r\\n");
    return TRUE;
}

static ULONG evio_blk_hw_find_adapter(PVOID DeviceExtension, PVOID HwContext, PVOID BusInformation,
    PCHAR ArgumentString, PPORT_CONFIGURATION_INFORMATION ConfigInfo, PBOOLEAN Reserved3)
{
    PEVIO_BLK_ADAPTER a = (PEVIO_BLK_ADAPTER)DeviceExtension;
    ULONG vid = 0;
    ULONG bus, slot;
    (void)HwContext; (void)BusInformation; (void)ArgumentString; (void)Reserved3;
    ev_blk_trace("evio-blk find_adapter\\r\\n");

    bus = ConfigInfo->SystemIoBusNumber;
    slot = ConfigInfo->SlotNumber;
    sBus = bus;
    sSlot = slot;
    {
        UCHAR c4[4] = {0, 0, 0, 0};
        StorPortGetBusData(DeviceExtension, PCIConfiguration, bus, slot, c4, 4);
        vid = (ULONG)c4[0] | ((ULONG)c4[1] << 8) | ((ULONG)c4[2] << 16) | ((ULONG)c4[3] << 24);
    }
    ev_blk_trace("evio-blk find_adapter vid=");
    ev_blk_trace_hex(vid, 8);
    ev_blk_trace("\\r\\n");
    if ((vid & 0xffff) != EVIO_BLK_VENDOR_ID || ((vid >> 16) & 0xffff) != EVIO_BLK_DEVICE_ID)
        return SP_RETURN_NOT_FOUND;

    ConfigInfo->AdapterInterfaceType = PCIBus;
    /* These fields are validated by StorPort after HwFindAdapter returns; leaving Master or
     * ScatterGather FALSE makes StorPort tear the adapter down (StorRemoveDevice before
     * HwInitialize) even when HwFindAdapter returned SP_RETURN_FOUND. */
    ConfigInfo->Master = TRUE;
    ConfigInfo->ScatterGather = TRUE;
    ConfigInfo->CachesData = TRUE;
    ConfigInfo->WmiDataProvider = FALSE;
    ConfigInfo->NumberOfPhysicalBreaks = 0x22;
    ConfigInfo->MaximumTransferLength = 0x22 * PAGE_SIZE;
    ConfigInfo->MaxIOsPerLun = 1;
    ConfigInfo->InitialLunQueueDepth = 1;
    ConfigInfo->MaxNumberOfIO = 1;
    ConfigInfo->AlignmentMask = 0x3;
    ConfigInfo->MapBuffers = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
    ConfigInfo->NeedPhysicalAddresses = TRUE;
    ConfigInfo->TaggedQueuing = TRUE;
    ConfigInfo->AutoRequestSense = TRUE;
    ConfigInfo->MultipleRequestPerLu = TRUE;
    ConfigInfo->ReceiveEvent = FALSE;
    ConfigInfo->MaximumNumberOfTargets = 1;
    ConfigInfo->MaximumNumberOfLogicalUnits = EVIO_BLK_MAX_LUNS;
    ConfigInfo->NumberOfBuses = 1;
    ConfigInfo->InitiatorBusId[0] = 7;
    ConfigInfo->SrbType = SRB_TYPE_SCSI_REQUEST_BLOCK;
    ConfigInfo->AddressType = 0;
    ConfigInfo->DeviceExtensionSize = sizeof(EVIO_BLK_ADAPTER);
    ConfigInfo->SpecificLuExtensionSize = 0;
    ConfigInfo->SrbExtensionSize = 0;
    ConfigInfo->Dma64BitAddresses = SCSI_DMA64_MINIPORT_FULL64BIT_SUPPORTED;
    ConfigInfo->VirtualDevice = FALSE;
    /* Save the translated PCI BAR access ranges: StorPort owns BAR assignment, so the driver
     * maps these directly instead of probing BAR sizes through config-space writes. */
    if (ConfigInfo->AccessRanges) {
        int ri;
        a->n_ranges = 0;
        for (ri = 0; ri < (int)ConfigInfo->NumberOfAccessRanges && ri < 6; ri++) {
            ACCESS_RANGE *ar = &(*ConfigInfo->AccessRanges)[ri];
            if (ar->RangeLength == 0)
                continue;
            a->range_start[a->n_ranges] = ar->RangeStart.QuadPart;
            a->range_len[a->n_ranges] = ar->RangeLength;
            a->n_ranges++;
        }
    }
    /* Reserve 256 KiB of contiguous uncached memory for virtqueue + request buffers. */
    {
        const ULONG want = 256 * 1024;
        PVOID va = StorPortGetUncachedExtension(DeviceExtension, ConfigInfo, want);
        if (va) {
            PHYSICAL_ADDRESS pa = MmGetPhysicalAddress(va);
            a->uncached_va = va;
            a->uncached_pa = (UINT64)pa.QuadPart;
            a->uncached_len = want;
            a->uncached_used = 0;
        }
    }
    ConfigInfo->SynchronizationModel = StorSynchronizeFullDuplex;
    ConfigInfo->HwMSInterruptRoutine = evio_blk_hw_ms_interrupt;
    ConfigInfo->InterruptSynchronizationMode = InterruptSynchronizePerMessage;
    ConfigInfo->WmiDataProvider = FALSE;
    ev_blk_trace("evio-blk cfg irq lvl=");
    ev_blk_trace_hex(ConfigInfo->BusInterruptLevel, 8);
    ev_blk_trace(" vec=");
    ev_blk_trace_hex(ConfigInfo->BusInterruptVector, 8);
    ev_blk_trace(" mode=");
    ev_blk_trace_hex((unsigned)ConfigInfo->InterruptMode, 2);
    ev_blk_trace(" nar=");
    ev_blk_trace_hex(ConfigInfo->NumberOfAccessRanges, 8);
    ev_blk_trace("\\r\\n");
    ev_blk_trace("evio-blk find_adapter FOUND returning\\r\\n");
    return SP_RETURN_FOUND;
}

static SCSI_ADAPTER_CONTROL_STATUS evio_blk_hw_adapter_control(PVOID DeviceExtension,
    SCSI_ADAPTER_CONTROL_TYPE ControlType, PVOID Parameters)
{
    PEVIO_BLK_ADAPTER a = (PEVIO_BLK_ADAPTER)DeviceExtension;
    (void)Parameters;
    ev_blk_trace("evio-blk adapter_control ct=");
    ev_blk_trace_hex((unsigned)ControlType, 8);
    ev_blk_trace("\\r\\n");
    switch (ControlType) {
    case ScsiStopAdapter:
        evio_blk_hw_stop(a);
        break;
    case ScsiRestartAdapter:
        (void)evio_blk_hw_start(a, DeviceExtension, a->Bus, a->Slot);
        break;
    case ScsiQuerySupportedControlTypes: {
        PSCSI_SUPPORTED_CONTROL_TYPE_LIST list = (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;
        ULONG i;
        if (list == NULL) break;
        for (i = 0; i < list->MaxControlType; i++)
            list->SupportedTypeList[i] = FALSE;
        if (list->MaxControlType > ScsiStopAdapter)
            list->SupportedTypeList[ScsiStopAdapter] = TRUE;
        if (list->MaxControlType > ScsiRestartAdapter)
            list->SupportedTypeList[ScsiRestartAdapter] = TRUE;
        break;
    }
    default:
        break;
    }
    return ScsiAdapterControlSuccess;
}

static VOID evio_blk_hw_free_resources(PVOID DeviceExtension)
{
    ev_blk_trace("evio-blk free_resources\\r\\n");
    evio_blk_hw_stop((PEVIO_BLK_ADAPTER)DeviceExtension);
}

NTSTATUS DriverEntry(PVOID DriverObject, PVOID RegistryPath)
{
    HW_INITIALIZATION_DATA init;
    ULONG len = 0;

    RtlZeroMemory(&init, sizeof(init));
    init.HwInitializationDataSize = sizeof(HW_INITIALIZATION_DATA);
    init.AdapterInterfaceType = PCIBus;
    init.HwInitialize = evio_blk_hw_initialize;
    init.HwStartIo = evio_blk_hw_startio;
    init.HwInterrupt = evio_blk_hw_interrupt;
    init.HwBuildIo = evio_blk_hw_buildio;
    init.HwFindAdapter = evio_blk_hw_find_adapter;
    init.HwResetBus = evio_blk_hw_reset_bus;
    init.HwDmaStarted = evio_blk_hw_dma_started;
    init.HwAdapterState = evio_blk_hw_adapter_state;
    init.DeviceExtensionSize = sizeof(EVIO_BLK_ADAPTER);
    init.SpecificLuExtensionSize = 0;
    init.SrbExtensionSize = 0;
    init.NumberOfAccessRanges = PCI_TYPE0_ADDRESSES;
    init.MapBuffers = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
    init.NeedPhysicalAddresses = FALSE;
    init.TaggedQueuing = FALSE;
    init.AutoRequestSense = TRUE;
    init.MultipleRequestPerLu = FALSE;
    init.ReceiveEvent = FALSE;
    init.HwAdapterControl = evio_blk_hw_adapter_control;
    init.HwFreeAdapterResources = evio_blk_hw_free_resources;

    ev_blk_trace("evio-blk DriverEntry\\r\\n");
    len = StorPortInitialize(DriverObject, RegistryPath, &init, NULL);
    ev_blk_trace("evio-blk StorPortInitialize ret=");
    ev_blk_trace_hex((unsigned)len, 8);
    ev_blk_trace("\r\n");
    return (NTSTATUS)len;
}

void evio_blk_hw_trace_dbg(const char *s)
{
    ev_blk_trace(s);
}
