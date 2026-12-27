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

    if (ev_srb_function(srb) != SRB_FUNCTION_EXECUTE_SCSI) {
        if (ev_srb_function(srb) == SRB_FUNCTION_RESET_BUS || ev_srb_function(srb) == SRB_FUNCTION_RESET_DEVICE) {
            srb->SrbStatus = SRB_STATUS_SUCCESS;
            StorPortNotification(RequestComplete, a->StorExt, srb);
            return TRUE;
        }
        srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        StorPortNotification(RequestComplete, a->StorExt, srb);
        return TRUE;
    }

    if (srb->CdbLength == 0)
        srb->CdbLength = 10;
    cdb = srb->Cdb;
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
    if (!NT_SUCCESS(evio_blk_hw_start(a, DeviceExtension, sBus, sSlot)))
        return FALSE;
    /* NOTE: the control device is created from DriverEntry once the port driver is up; creating
     * it inside HwInitialize can deadlock boot. */
    return TRUE;
}

static BOOLEAN evio_blk_hw_startio(PVOID DeviceExtension, PSCSI_REQUEST_BLOCK Srb)
{
    return evio_blk_startio((PEVIO_BLK_ADAPTER)DeviceExtension, Srb);
}

static BOOLEAN evio_blk_hw_reset_bus(PVOID DeviceExtension, ULONG PathId)
{
    (void)DeviceExtension; (void)PathId;
    return TRUE;
}

static VOID evio_blk_hw_dma_started(PVOID DeviceExtension) { (void)DeviceExtension; }

static BOOLEAN evio_blk_hw_adapter_state(PVOID DeviceExtension, PVOID Context, BOOLEAN SaveState)
{
    (void)DeviceExtension; (void)Context; (void)SaveState;
    return TRUE;
}

static ULONG evio_blk_hw_find_adapter(PVOID DeviceExtension, PVOID HwContext, PVOID BusInformation,
    PCHAR ArgumentString, PPORT_CONFIGURATION_INFORMATION ConfigInfo, PBOOLEAN Reserved3)
{
    ULONG vid = 0;
    ULONG bus, slot;
    (void)HwContext; (void)BusInformation; (void)ArgumentString; (void)Reserved3;

    bus = ConfigInfo->SystemIoBusNumber;
    slot = ConfigInfo->SlotNumber;
    sBus = bus;
    sSlot = slot;
    vid = StorPortGetBusData(DeviceExtension, PCIConfiguration, bus, slot, NULL, 0);
    /* StorPortGetBusData returns the vendor/device id in the low 32 bits when Buffer is NULL
     * on some stacks; more portably read the first 4 bytes of config space. */
    {
        UCHAR c4[4] = {0, 0, 0, 0};
        StorPortGetBusData(DeviceExtension, PCIConfiguration, bus, slot, c4, 4);
        vid = (ULONG)c4[0] | ((ULONG)c4[1] << 8) | ((ULONG)c4[2] << 16) | ((ULONG)c4[3] << 24);
    }
    if ((vid & 0xffff) != EVIO_BLK_VENDOR_ID || ((vid >> 16) & 0xffff) != EVIO_BLK_DEVICE_ID)
        return SP_RETURN_NOT_FOUND;

    ConfigInfo->AdapterInterfaceType = PCIBus;
    ConfigInfo->MaximumTransferLength = 0x100000; /* 1 MiB per SRB; core chunks in StartIo */
    ConfigInfo->NumberOfPhysicalBreaks = 0x20;
    ConfigInfo->AlignmentMask = 0;
    ConfigInfo->NumberOfAccessRanges = 0;
    ConfigInfo->MapBuffers = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
    ConfigInfo->NeedPhysicalAddresses = FALSE;
    ConfigInfo->TaggedQueuing = FALSE;
    ConfigInfo->AutoRequestSense = TRUE;
    ConfigInfo->MultipleRequestPerLu = FALSE;
    ConfigInfo->ReceiveEvent = FALSE;
    ConfigInfo->MaximumNumberOfTargets = 1;
    ConfigInfo->NumberOfBuses = 1;
    ConfigInfo->InitiatorBusId[0] = 7;
    ConfigInfo->SrbType = SRB_TYPE_SCSI_REQUEST_BLOCK;
    ConfigInfo->AddressType = 0;
    ConfigInfo->DeviceExtensionSize = sizeof(EVIO_BLK_ADAPTER);
    ConfigInfo->SpecificLuExtensionSize = 0;
    ConfigInfo->SrbExtensionSize = 0;
    ConfigInfo->Dma64BitAddresses = 0;
    ConfigInfo->VirtualDevice = FALSE;
    ConfigInfo->SynchronizationModel = StorSynchronizeHalfDuplex;
    return SP_RETURN_FOUND;
}

static SCSI_ADAPTER_CONTROL_STATUS evio_blk_hw_adapter_control(PVOID DeviceExtension,
    SCSI_ADAPTER_CONTROL_TYPE ControlType, PVOID Parameters)
{
    PEVIO_BLK_ADAPTER a = (PEVIO_BLK_ADAPTER)DeviceExtension;
    (void)Parameters;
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
    init.HwInterrupt = NULL;
    init.HwFindAdapter = evio_blk_hw_find_adapter;
    init.HwResetBus = evio_blk_hw_reset_bus;
    init.HwDmaStarted = evio_blk_hw_dma_started;
    init.HwAdapterState = evio_blk_hw_adapter_state;
    init.DeviceExtensionSize = sizeof(EVIO_BLK_ADAPTER);
    init.SpecificLuExtensionSize = 0;
    init.SrbExtensionSize = 0;
    init.NumberOfAccessRanges = 0;
    init.MapBuffers = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
    init.NeedPhysicalAddresses = FALSE;
    init.TaggedQueuing = FALSE;
    init.AutoRequestSense = TRUE;
    init.MultipleRequestPerLu = FALSE;
    init.ReceiveEvent = FALSE;
    init.HwAdapterControl = evio_blk_hw_adapter_control;
    init.HwFreeAdapterResources = evio_blk_hw_free_resources;

    len = StorPortInitialize(DriverObject, RegistryPath, &init, NULL);
    /* Create the control device (\\Device\\EvioBlkCtl) after StorPortInitialize so the port
     * driver is already initialised; it lives on its own driver object via IoCreateDriver. */
    if (NT_SUCCESS((NTSTATUS)len))
        evio_blk_ctl_create(DriverObject);
    return (NTSTATUS)len;
}
