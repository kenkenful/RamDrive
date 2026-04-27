#include <ntddk.h>
#include <storport.h>
//#include <scsi.h>

#define RAMDISK_SIZE_MB        64
#define RAMDISK_SECTOR_SIZE    512
#define RAMDISK_SIZE_BYTES     ((ULONGLONG)RAMDISK_SIZE_MB * 1024 * 1024)
#define RAMDISK_SECTOR_COUNT   (RAMDISK_SIZE_BYTES / RAMDISK_SECTOR_SIZE)

#define RAMDISK_TAG 'dmaR'

typedef struct _RAMDISK_DEVICE_EXTENSION {
    PUCHAR DiskImage;
    ULONGLONG DiskSize;
    ULONG SectorSize;
    BOOLEAN Initialized;
} RAMDISK_DEVICE_EXTENSION, * PRAMDISK_DEVICE_EXTENSION;

static
ULONGLONG
CdbGetBe64(
    _In_ PUCHAR p
)
{
    return ((ULONGLONG)p[0] << 56) |
        ((ULONGLONG)p[1] << 48) |
        ((ULONGLONG)p[2] << 40) |
        ((ULONGLONG)p[3] << 32) |
        ((ULONGLONG)p[4] << 24) |
        ((ULONGLONG)p[5] << 16) |
        ((ULONGLONG)p[6] << 8) |
        ((ULONGLONG)p[7]);
}

static
ULONG
CdbGetBe32(
    _In_ PUCHAR p
)
{
    return ((ULONG)p[0] << 24) |
        ((ULONG)p[1] << 16) |
        ((ULONG)p[2] << 8) |
        ((ULONG)p[3]);
}

static
USHORT
CdbGetBe16(
    _In_ PUCHAR p
)
{
    return (USHORT)(((USHORT)p[0] << 8) | p[1]);
}

static
VOID
StoreBe16(
    _Out_writes_bytes_(2) PUCHAR p,
    _In_ USHORT v
)
{
    p[0] = (UCHAR)((v >> 8) & 0xff);
    p[1] = (UCHAR)(v & 0xff);
}

static
VOID
StoreBe32(
    _Out_writes_bytes_(4) PUCHAR p,
    _In_ ULONG v
)
{
    p[0] = (UCHAR)((v >> 24) & 0xff);
    p[1] = (UCHAR)((v >> 16) & 0xff);
    p[2] = (UCHAR)((v >> 8) & 0xff);
    p[3] = (UCHAR)(v & 0xff);
}

static
VOID
StoreBe64(
    _Out_writes_bytes_(8) PUCHAR p,
    _In_ ULONGLONG v
)
{
    p[0] = (UCHAR)((v >> 56) & 0xff);
    p[1] = (UCHAR)((v >> 48) & 0xff);
    p[2] = (UCHAR)((v >> 40) & 0xff);
    p[3] = (UCHAR)((v >> 32) & 0xff);
    p[4] = (UCHAR)((v >> 24) & 0xff);
    p[5] = (UCHAR)((v >> 16) & 0xff);
    p[6] = (UCHAR)((v >> 8) & 0xff);
    p[7] = (UCHAR)(v & 0xff);
}

static
VOID
SetCheckCondition(
    _In_ PSCSI_REQUEST_BLOCK Srb,
    _In_ UCHAR SenseKey,
    _In_ UCHAR Asc,
    _In_ UCHAR Ascq
)
{
    Srb->SrbStatus = SRB_STATUS_ERROR;
    Srb->ScsiStatus = SCSISTAT_CHECK_CONDITION;

    if (Srb->SenseInfoBuffer && Srb->SenseInfoBufferLength >= sizeof(SENSE_DATA)) {
        PSENSE_DATA sense = (PSENSE_DATA)Srb->SenseInfoBuffer;
        RtlZeroMemory(sense, Srb->SenseInfoBufferLength);

        sense->ErrorCode = 0x70;
        sense->Valid = 1;
        sense->SenseKey = SenseKey;
        sense->AdditionalSenseLength = 0x0a;
        sense->AdditionalSenseCode = Asc;
        sense->AdditionalSenseCodeQualifier = Ascq;

        Srb->SrbStatus |= SRB_STATUS_AUTOSENSE_VALID;
    }
}

static
PVOID
GetSrbDataBuffer(
    _In_ PVOID HwDeviceExtension,
    _In_ PSCSI_REQUEST_BLOCK Srb
)
{
    PVOID systemAddress = NULL;
    ULONG status;

    status = StorPortGetSystemAddress(
        HwDeviceExtension,
        Srb,
        &systemAddress
    );

    if (status == STOR_STATUS_SUCCESS && systemAddress != NULL) {
        return systemAddress;
    }

    return Srb->DataBuffer;
}

static
VOID
CompleteSrb(
    _In_ PVOID HwDeviceExtension,
    _In_ PSCSI_REQUEST_BLOCK Srb
)
{
    StorPortNotification(RequestComplete, HwDeviceExtension, Srb);
    StorPortNotification(NextRequest, HwDeviceExtension);
}

static
BOOLEAN
HandleInquiry(
    _In_ PVOID HwDeviceExtension,
    _In_ PSCSI_REQUEST_BLOCK Srb
)
{
    UNREFERENCED_PARAMETER(HwDeviceExtension);

    PINQUIRYDATA inq;
    ULONG len;

    inq = (PINQUIRYDATA)GetSrbDataBuffer(HwDeviceExtension, Srb);
    if (!inq) {
        SetCheckCondition(Srb, SCSI_SENSE_ILLEGAL_REQUEST, 0x24, 0x00);
        return TRUE;
    }

    len = min(Srb->DataTransferLength, sizeof(INQUIRYDATA));
    RtlZeroMemory(inq, len);

    inq->DeviceType = DIRECT_ACCESS_DEVICE;
    inq->DeviceTypeQualifier = DEVICE_QUALIFIER_ACTIVE;
    inq->RemovableMedia = FALSE;
    inq->Versions = 0x05;
    inq->ResponseDataFormat = 2;
    inq->AdditionalLength = 31;

    RtlCopyMemory(inq->VendorId, "GPTDRV  ", 8);
    RtlCopyMemory(inq->ProductId, "RAM DISK        ", 16);
    RtlCopyMemory(inq->ProductRevisionLevel, "0001", 4);

    Srb->DataTransferLength = len;
    Srb->SrbStatus = SRB_STATUS_SUCCESS;
    Srb->ScsiStatus = SCSISTAT_GOOD;
    return TRUE;
}

static
BOOLEAN
HandleReadCapacity10(
    _In_ PVOID HwDeviceExtension,
    _In_ PSCSI_REQUEST_BLOCK Srb
)
{
    PRAMDISK_DEVICE_EXTENSION devExt = (PRAMDISK_DEVICE_EXTENSION)HwDeviceExtension;
    PUCHAR buf;
    ULONGLONG lastLba;

    buf = (PUCHAR)GetSrbDataBuffer(HwDeviceExtension, Srb);
    if (!buf || Srb->DataTransferLength < 8) {
        SetCheckCondition(Srb, SCSI_SENSE_ILLEGAL_REQUEST, 0x24, 0x00);
        return TRUE;
    }

    lastLba = (devExt->DiskSize / devExt->SectorSize) - 1;

    /*
     * READ CAPACITY(10) can report only 32-bit LBA.
     */
    if (lastLba > 0xffffffffULL) {
        lastLba = 0xffffffffULL;
    }

    RtlZeroMemory(buf, Srb->DataTransferLength);
    StoreBe32(buf + 0, (ULONG)lastLba);
    StoreBe32(buf + 4, devExt->SectorSize);

    Srb->DataTransferLength = 8;
    Srb->SrbStatus = SRB_STATUS_SUCCESS;
    Srb->ScsiStatus = SCSISTAT_GOOD;
    return TRUE;
}

static
BOOLEAN
HandleReadCapacity16(
    _In_ PVOID HwDeviceExtension,
    _In_ PSCSI_REQUEST_BLOCK Srb
)
{
    PRAMDISK_DEVICE_EXTENSION devExt = (PRAMDISK_DEVICE_EXTENSION)HwDeviceExtension;
    PUCHAR buf;
    ULONGLONG lastLba;

    buf = (PUCHAR)GetSrbDataBuffer(HwDeviceExtension, Srb);
    if (!buf || Srb->DataTransferLength < 32) {
        SetCheckCondition(Srb, SCSI_SENSE_ILLEGAL_REQUEST, 0x24, 0x00);
        return TRUE;
    }

    lastLba = (devExt->DiskSize / devExt->SectorSize) - 1;

    RtlZeroMemory(buf, Srb->DataTransferLength);
    StoreBe64(buf + 0, lastLba);
    StoreBe32(buf + 8, devExt->SectorSize);

    Srb->DataTransferLength = 32;
    Srb->SrbStatus = SRB_STATUS_SUCCESS;
    Srb->ScsiStatus = SCSISTAT_GOOD;
    return TRUE;
}

static
BOOLEAN
HandleModeSense(
    _In_ PVOID HwDeviceExtension,
    _In_ PSCSI_REQUEST_BLOCK Srb
)
{
    UNREFERENCED_PARAMETER(HwDeviceExtension);

    PUCHAR buf;

    buf = (PUCHAR)GetSrbDataBuffer(HwDeviceExtension, Srb);
    if (!buf) {
        SetCheckCondition(Srb, SCSI_SENSE_ILLEGAL_REQUEST, 0x24, 0x00);
        return TRUE;
    }

    RtlZeroMemory(buf, Srb->DataTransferLength);

    /*
     * Minimal MODE SENSE response.
     *
     * MODE SENSE(6):
     *   byte 0 = mode data length
     *   byte 1 = medium type
     *   byte 2 = device-specific parameter
     *   byte 3 = block descriptor length
     *
     * MODE SENSE(10):
     *   byte 0-1 = mode data length
     *   byte 2 = medium type
     *   byte 3 = device-specific parameter
     *   byte 6-7 = block descriptor length
     */
    if (Srb->Cdb[0] == SCSIOP_MODE_SENSE) {
        if (Srb->DataTransferLength >= 4) {
            buf[0] = 3;
            Srb->DataTransferLength = 4;
        }
    }
    else {
        if (Srb->DataTransferLength >= 8) {
            StoreBe16(buf + 0, 6);
            Srb->DataTransferLength = 8;
        }
    }

    Srb->SrbStatus = SRB_STATUS_SUCCESS;
    Srb->ScsiStatus = SCSISTAT_GOOD;
    return TRUE;
}

static
BOOLEAN
HandleReportLuns(
    _In_ PVOID HwDeviceExtension,
    _In_ PSCSI_REQUEST_BLOCK Srb
)
{
    UNREFERENCED_PARAMETER(HwDeviceExtension);

    PUCHAR buf;

    buf = (PUCHAR)GetSrbDataBuffer(HwDeviceExtension, Srb);
    if (!buf || Srb->DataTransferLength < 16) {
        SetCheckCondition(Srb, SCSI_SENSE_ILLEGAL_REQUEST, 0x24, 0x00);
        return TRUE;
    }

    RtlZeroMemory(buf, Srb->DataTransferLength);

    /*
     * One LUN.
     * byte 0-3: LUN list length = 8
     * byte 8-15: LUN 0
     */
    StoreBe32(buf + 0, 8);

    Srb->DataTransferLength = 16;
    Srb->SrbStatus = SRB_STATUS_SUCCESS;
    Srb->ScsiStatus = SCSISTAT_GOOD;
    return TRUE;
}

static
BOOLEAN
HandleReadWrite(
    _In_ PVOID HwDeviceExtension,
    _In_ PSCSI_REQUEST_BLOCK Srb,
    _In_ BOOLEAN IsWrite
)
{
    PRAMDISK_DEVICE_EXTENSION devExt = (PRAMDISK_DEVICE_EXTENSION)HwDeviceExtension;
    PUCHAR buf;
    ULONGLONG lba;
    ULONG blocks;
    ULONGLONG offset;
    ULONGLONG bytes;

    buf = (PUCHAR)GetSrbDataBuffer(HwDeviceExtension, Srb);
    if (!buf) {
        SetCheckCondition(Srb, SCSI_SENSE_ILLEGAL_REQUEST, 0x24, 0x00);
        return TRUE;
    }

    switch (Srb->Cdb[0]) {
    case SCSIOP_READ:
    case SCSIOP_WRITE:
        lba = CdbGetBe32(&Srb->Cdb[2]);
        blocks = CdbGetBe16(&Srb->Cdb[7]);
        break;

    case SCSIOP_READ16:
    case SCSIOP_WRITE16:
        lba = CdbGetBe64(&Srb->Cdb[2]);
        blocks = CdbGetBe32(&Srb->Cdb[10]);
        break;

    default:
        SetCheckCondition(Srb, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
        return TRUE;
    }

    bytes = (ULONGLONG)blocks * devExt->SectorSize;
    offset = lba * devExt->SectorSize;

    if (blocks == 0) {
        Srb->DataTransferLength = 0;
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        Srb->ScsiStatus = SCSISTAT_GOOD;
        return TRUE;
    }

    if (offset >= devExt->DiskSize || bytes > devExt->DiskSize - offset) {
        SetCheckCondition(Srb, SCSI_SENSE_ILLEGAL_REQUEST, 0x21, 0x00);
        return TRUE;
    }

    if (Srb->DataTransferLength < bytes) {
        SetCheckCondition(Srb, SCSI_SENSE_ILLEGAL_REQUEST, 0x1a, 0x00);
        return TRUE;
    }

    if (IsWrite) {
        RtlCopyMemory(devExt->DiskImage + offset, buf, (SIZE_T)bytes);
    }
    else {
        RtlCopyMemory(buf, devExt->DiskImage + offset, (SIZE_T)bytes);
    }

    Srb->DataTransferLength = (ULONG)bytes;
    Srb->SrbStatus = SRB_STATUS_SUCCESS;
    Srb->ScsiStatus = SCSISTAT_GOOD;
    return TRUE;
}

static
BOOLEAN
HandleExecuteScsi(
    _In_ PVOID HwDeviceExtension,
    _In_ PSCSI_REQUEST_BLOCK Srb
)
{
    switch (Srb->Cdb[0]) {
    case SCSIOP_TEST_UNIT_READY:
    case SCSIOP_START_STOP_UNIT:
    case SCSIOP_SYNCHRONIZE_CACHE:
    case SCSIOP_VERIFY:
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        Srb->ScsiStatus = SCSISTAT_GOOD;
        return TRUE;

    case SCSIOP_INQUIRY:
        return HandleInquiry(HwDeviceExtension, Srb);

    case SCSIOP_READ_CAPACITY:
        return HandleReadCapacity10(HwDeviceExtension, Srb);

    case SCSIOP_SERVICE_ACTION_IN16:
        /*
         * READ CAPACITY(16)
         * CDB[1] & 0x1f == 0x10
         */
        if ((Srb->Cdb[1] & 0x1f) == 0x10) {
            return HandleReadCapacity16(HwDeviceExtension, Srb);
        }
        break;

    case SCSIOP_MODE_SENSE:
    case SCSIOP_MODE_SENSE10:
        return HandleModeSense(HwDeviceExtension, Srb);

    case SCSIOP_REPORT_LUNS:
        return HandleReportLuns(HwDeviceExtension, Srb);

    case SCSIOP_READ:
    case SCSIOP_READ16:
        return HandleReadWrite(HwDeviceExtension, Srb, FALSE);

    case SCSIOP_WRITE:
    case SCSIOP_WRITE16:
        return HandleReadWrite(HwDeviceExtension, Srb, TRUE);

    case SCSIOP_REQUEST_SENSE:
    {
        PUCHAR buf = (PUCHAR)GetSrbDataBuffer(HwDeviceExtension, Srb);
        if (buf && Srb->DataTransferLength >= sizeof(SENSE_DATA)) {
            RtlZeroMemory(buf, Srb->DataTransferLength);
            Srb->DataTransferLength = sizeof(SENSE_DATA);
            Srb->SrbStatus = SRB_STATUS_SUCCESS;
            Srb->ScsiStatus = SCSISTAT_GOOD;
            return TRUE;
        }
        break;
    }

    default:
        break;
    }

    SetCheckCondition(Srb, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
    return TRUE;
}

static
ULONG
RamDiskHwFindAdapter(
    _In_ PVOID HwDeviceExtension,
    _In_ PVOID HwContext,
    _In_ PVOID BusInformation,
    _In_ PCHAR ArgumentString,
    _Inout_ PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    _Out_ PBOOLEAN Again
)
{
    PRAMDISK_DEVICE_EXTENSION devExt = (PRAMDISK_DEVICE_EXTENSION)HwDeviceExtension;

    UNREFERENCED_PARAMETER(HwContext);
    UNREFERENCED_PARAMETER(BusInformation);
    UNREFERENCED_PARAMETER(ArgumentString);

    *Again = FALSE;

    devExt->DiskImage = NULL;
    devExt->DiskSize = RAMDISK_SIZE_BYTES;
    devExt->SectorSize = RAMDISK_SECTOR_SIZE;
    devExt->Initialized = FALSE;

    ConfigInfo->NumberOfBuses = 1;
    ConfigInfo->MaximumNumberOfTargets = 1;
    ConfigInfo->MaximumNumberOfLogicalUnits = 1;

    ConfigInfo->ScatterGather = TRUE;
    ConfigInfo->Master = FALSE;
    ConfigInfo->CachesData = FALSE;
    ConfigInfo->AdapterScansDown = FALSE;
    ConfigInfo->MaximumTransferLength = 1024 * 1024;
    ConfigInfo->NumberOfPhysicalBreaks = 128;
    ConfigInfo->AlignmentMask = 0;

    /*
     * This is important for virtual Storport miniport.
     */
    ConfigInfo->VirtualDevice = TRUE;

    return SP_RETURN_FOUND;
}

static
BOOLEAN
RamDiskHwInitialize(
    _In_ PVOID HwDeviceExtension
)
{
    PRAMDISK_DEVICE_EXTENSION devExt = (PRAMDISK_DEVICE_EXTENSION)HwDeviceExtension;
    ULONG status;

    if (devExt->Initialized) {
        return TRUE;
    }

    status = StorPortAllocatePool(
        HwDeviceExtension,
        (SIZE_T)devExt->DiskSize,
        RAMDISK_TAG,
        (PVOID*)&devExt->DiskImage
    );

    if (status != STOR_STATUS_SUCCESS || devExt->DiskImage == NULL) {
        return FALSE;
    }

    RtlZeroMemory(devExt->DiskImage, (SIZE_T)devExt->DiskSize);
    devExt->Initialized = TRUE;

    return TRUE;
}

static
BOOLEAN
RamDiskHwStartIo(
    _In_ PVOID HwDeviceExtension,
    _In_ PSCSI_REQUEST_BLOCK Srb
)
{
    PRAMDISK_DEVICE_EXTENSION devExt = (PRAMDISK_DEVICE_EXTENSION)HwDeviceExtension;

    if (!devExt->Initialized || !devExt->DiskImage) {
        Srb->SrbStatus = SRB_STATUS_ERROR;
        Srb->ScsiStatus = SCSISTAT_CHECK_CONDITION;
        CompleteSrb(HwDeviceExtension, Srb);
        return TRUE;
    }

    switch (Srb->Function) {
    case SRB_FUNCTION_EXECUTE_SCSI:
        HandleExecuteScsi(HwDeviceExtension, Srb);
        break;

    case SRB_FUNCTION_FLUSH:
    case SRB_FUNCTION_SHUTDOWN:
    case SRB_FUNCTION_POWER:
    case SRB_FUNCTION_PNP:
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        Srb->ScsiStatus = SCSISTAT_GOOD;
        break;

    default:
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        Srb->ScsiStatus = SCSISTAT_CHECK_CONDITION;
        break;
    }

    CompleteSrb(HwDeviceExtension, Srb);
    return TRUE;
}

static
BOOLEAN
RamDiskHwResetBus(
    _In_ PVOID HwDeviceExtension,
    _In_ ULONG PathId
)
{
    UNREFERENCED_PARAMETER(HwDeviceExtension);
    UNREFERENCED_PARAMETER(PathId);

    return TRUE;
}

static
VOID
RamDiskHwFreeAdapterResources(
    _In_ PVOID HwDeviceExtension
)
{
    PRAMDISK_DEVICE_EXTENSION devExt = (PRAMDISK_DEVICE_EXTENSION)HwDeviceExtension;

    if (devExt->DiskImage) {
        StorPortFreePool(HwDeviceExtension, devExt->DiskImage);
        devExt->DiskImage = NULL;
    }

    devExt->Initialized = FALSE;
}

ULONG
DriverEntry(
    _In_ PVOID DriverObject,
    _In_ PVOID RegistryPath
)
{
    HW_INITIALIZATION_DATA hwInit;

    RtlZeroMemory(&hwInit, sizeof(hwInit));

    hwInit.HwInitializationDataSize = sizeof(HW_INITIALIZATION_DATA);

    hwInit.AdapterInterfaceType = Internal;

    hwInit.HwFindAdapter = RamDiskHwFindAdapter;
    hwInit.HwInitialize = RamDiskHwInitialize;
    hwInit.HwStartIo = RamDiskHwStartIo;
    hwInit.HwResetBus = RamDiskHwResetBus;
    hwInit.HwFreeAdapterResources = RamDiskHwFreeAdapterResources;

    hwInit.DeviceExtensionSize = sizeof(RAMDISK_DEVICE_EXTENSION);
    hwInit.SpecificLuExtensionSize = 0;
    hwInit.SrbExtensionSize = 0;
    hwInit.NumberOfAccessRanges = 0;

    return StorPortInitialize(
        DriverObject,
        RegistryPath,
        &hwInit,
        NULL
    );
}