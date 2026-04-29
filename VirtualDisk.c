#include "VirtualDisk.h"

#define VDISK_REG_DISK_SIZE "DiskSize"
#define VDISK_REG_BLOCK_SIZE "BlockSize"

// Minimal REQUEST SENSE(6) CDB layout used to inspect the descriptor-format bit.
// The WDK headers used by this project do not provide a convenient typed view.
typedef struct _CDB6_REQUEST_SENSE {
    UCHAR OperationCode;
    UCHAR DescFormat : 1;
    UCHAR Reserved1 : 7;
    UCHAR Reserved2[2];
    UCHAR AllocationLength;
    UCHAR Control;
} CDB6_REQUEST_SENSE, * PCDB6_REQUEST_SENSE;

static BOOLEAN
VDiskIsSupportedOs(void)
{
    OSVERSIONINFOW version;

    // The driver relies on the Storport virtual miniport path and SRB helper
    // routines, so reject operating systems older than Windows 8 early.
    RtlZeroMemory(&version, sizeof(version));
    version.dwOSVersionInfoSize = sizeof(version);
    return NT_SUCCESS(RtlGetVersion(&version)) && version.dwMajorVersion >= 8;
}

static VOID
VDiskSetSize(PVIRTUAL_DISK_EXTENSION disk, ULONG64 diskBytes, ULONG blockBytes)
{
    // Keep all capacity-related fields in sync. SCSI capacity commands expose
    // the last valid LBA, while internal validation is easier with a block count.
    disk->DiskBytes = diskBytes;
    disk->BytesPerBlock = blockBytes;
    disk->BlockCount = diskBytes / blockBytes;
    disk->LastLba = disk->BlockCount - 1;
}

static VOID
VDiskLoadRegistry(PVIRTUAL_DISK_EXTENSION disk)
{
    UCHAR* buffer;
    ULONG bufferSize;
    ULONG readSize;
    ULONG diskMb;
    ULONG blockSize;

    VDiskSetSize(disk, VDISK_DEFAULT_DISK_BYTES, VDISK_DEFAULT_BLOCK_SIZE);

    // Start with safe defaults, then optionally override them from the driver's
    // Parameters registry key: DiskSize is in MB and BlockSize is in bytes.
    bufferSize = sizeof(ULONG);
    buffer = StorPortAllocateRegistryBuffer(disk, &bufferSize);
    if (buffer == NULL) {
        return;
    }

    diskMb = 0;
    blockSize = 0;

    RtlZeroMemory(buffer, bufferSize);
    readSize = bufferSize;
    if (StorPortRegistryRead(disk, (PUCHAR)VDISK_REG_DISK_SIZE, TRUE,
        MINIPORT_REG_DWORD, buffer, &readSize)) {
        StorPortCopyMemory(&diskMb, buffer, sizeof(diskMb));
    }

    RtlZeroMemory(buffer, bufferSize);
    readSize = bufferSize;
    if (StorPortRegistryRead(disk, (PUCHAR)VDISK_REG_BLOCK_SIZE, TRUE,
        MINIPORT_REG_DWORD, buffer, &readSize)) {
        StorPortCopyMemory(&blockSize, buffer, sizeof(blockSize));
    }

    if (blockSize != 512 && blockSize != 4096) {
        blockSize = VDISK_DEFAULT_BLOCK_SIZE;
    }

    if (diskMb == 0) {
        diskMb = VDISK_DEFAULT_DISK_MB;
    }

    VDiskSetSize(disk, (ULONG64)diskMb * VDISK_MB, blockSize);
    StorPortFreeRegistryBuffer(disk, buffer);
}

static BOOLEAN
VDiskStart(PVIRTUAL_DISK_EXTENSION disk)
{
    ULONG status;

    // Initialize stable identity data first, load the requested geometry, and
    // allocate the RAM buffer that becomes the entire virtual disk surface.
    RtlStringCbCopyA((NTSTRSAFE_PSTR)disk->Serial, sizeof(disk->Serial), VDISK_DISK_SERIAL);
    RtlStringCbLengthA((STRSAFE_PCNZCH)disk->Serial, sizeof(disk->Serial), &disk->SerialLength);
    VDiskLoadRegistry(disk);

    status = StorPortAllocatePool(disk, (ULONG)disk->DiskBytes, VDISK_TAG_DISK, (PVOID*)&disk->Disk);
    if (status != STOR_STATUS_SUCCESS) {
        disk->Disk = NULL;
        return FALSE;
    }

    RtlZeroMemory(disk->Disk, (SIZE_T)disk->DiskBytes);
    return TRUE;
}

static VOID
VDiskStop(PVIRTUAL_DISK_EXTENSION disk)
{
    // Release the backing store when Storport tears down the adapter instance.
    // The disk is volatile, so no flush or persistence step is required.
    if (disk->Disk != NULL) {
        StorPortFreePool(disk, disk->Disk);
        disk->Disk = NULL;
    }
}

static BOOLEAN
VDiskIsValidRange(PVIRTUAL_DISK_EXTENSION disk, ULONG64 lba, ULONG blocks)
{
    // A zero-block transfer is valid in SCSI and should succeed without touching
    // the backing buffer. Non-zero transfers must fit completely inside the disk.
    return blocks == 0 || (lba < disk->BlockCount && blocks <= disk->BlockCount - lba);
}

static UCHAR
VDiskCopy(PVIRTUAL_DISK_EXTENSION disk, ULONG64 lba, ULONG blocks, PVOID buffer, BOOLEAN write)
{
    ULONG64 offset;
    ULONG bytes;

    // Translate the LBA range into a byte range and copy between the SRB data
    // buffer and the RAM disk. Range checks happen before calculating the offset.
    if (buffer == NULL || !VDiskIsValidRange(disk, lba, blocks)) {
        return SRB_STATUS_ERROR;
    }

    bytes = blocks * disk->BytesPerBlock;
    offset = lba * disk->BytesPerBlock;
    if (write) {
        StorPortCopyMemory(disk->Disk + offset, buffer, bytes);
    }
    else {
        StorPortCopyMemory(buffer, disk->Disk + offset, bytes);
    }

    return SRB_STATUS_SUCCESS;
}

static PVIRTUAL_DISK_SRB
VDiskGetSrb(PSTORAGE_REQUEST_BLOCK srb, PVOID deviceExtension)
{
    PVIRTUAL_DISK_SRB context;

    // Storport provides per-request miniport context storage. Populate it with
    // the decoded SRB fields that the command handlers need.
    context = (PVIRTUAL_DISK_SRB)SrbGetMiniportContext(srb);
    RtlZeroMemory(context, sizeof(*context));

    context->Device = (PVIRTUAL_DISK_EXTENSION)deviceExtension;
    context->Srb = srb;
    context->Function = SrbGetSrbFunction(srb);
    context->Cdb = SrbGetCdb(srb);
    context->PnpData = (PSRBEX_DATA_PNP)SrbGetSrbExDataByType(srb, SrbExDataTypePnP);
    context->DataBuffer = SrbGetDataBuffer(srb);
    context->DataLength = SrbGetDataTransferLength(srb);
    context->Target = SrbGetTargetId(srb);
    context->Lun = SrbGetLun(srb);

    return context;
}

static VOID
VDiskSetSense(PVIRTUAL_DISK_SRB srb, UCHAR* srbStatus)
{
    PSENSE_DATA sense;
    UCHAR senseLength;

    if (*srbStatus == SRB_STATUS_SUCCESS) {
        SrbSetScsiStatus(srb->Srb, SCSISTAT_GOOD);
        return;
    }

    if (*srbStatus == SRB_STATUS_PENDING) {
        return;
    }

    // For failed commands, return a simple fixed-format ILLEGAL REQUEST sense
    // buffer so the port driver and class driver receive actionable error data.
    sense = (PSENSE_DATA)SrbGetSenseInfoBuffer(srb->Srb);
    senseLength = SrbGetSenseInfoBufferLength(srb->Srb);
    if (sense == NULL || senseLength == 0) {
        SrbSetScsiStatus(srb->Srb, SCSISTAT_CONDITION_MET);
        return;
    }

    RtlZeroMemory(sense, senseLength);
    sense->ErrorCode = SCSI_SENSE_ERRORCODE_FIXED_CURRENT;
    sense->SenseKey = SCSI_SENSE_ILLEGAL_REQUEST;
    sense->AdditionalSenseLength = senseLength - FIELD_OFFSET(SENSE_DATA, AdditionalSenseLength);
    sense->AdditionalSenseCode = SCSI_ADSENSE_ILLEGAL_COMMAND;
    SrbSetScsiStatus(srb->Srb, SCSISTAT_CHECK_CONDITION);
    *srbStatus |= SRB_STATUS_AUTOSENSE_VALID;
}

static VOID
VDiskCompleteSrb(PVIRTUAL_DISK_SRB srb, UCHAR srbStatus)
{
    VDiskSetSense(srb, &srbStatus);
    SrbSetSrbStatus(srb->Srb, srbStatus);
    StorPortNotification(RequestComplete, srb->Device, srb->Srb);
}

static VOID
VDiskSetTransferLength(PVIRTUAL_DISK_SRB srb, ULONG length)
{
    SrbSetDataTransferLength(srb->Srb, length);
}

static VOID
VDiskParseReadWrite(PCDB cdb, ULONG64* lba, ULONG* blocks)
{
    *lba = 0;
    *blocks = 0;

    // Extract the LBA and transfer length from every READ/WRITE/VERIFY CDB
    // variant. Multi-byte SCSI fields are big-endian and must be byte-swapped.
    switch (cdb->AsByte[0]) {
    case SCSIOP_READ6:
    case SCSIOP_WRITE6:
        *lba = ((ULONG64)cdb->CDB6READWRITE.LogicalBlockMsb1 << 16) |
            ((ULONG64)cdb->CDB6READWRITE.LogicalBlockMsb0 << 8) |
            cdb->CDB6READWRITE.LogicalBlockLsb;
        *blocks = cdb->CDB6READWRITE.TransferBlocks ? cdb->CDB6READWRITE.TransferBlocks : 256;
        break;
    case SCSIOP_READ:
    case SCSIOP_WRITE:
    case SCSIOP_VERIFY:
        REVERSE_BYTES_4(lba, &cdb->CDB10.LogicalBlockByte0);
        REVERSE_BYTES_2(blocks, &cdb->CDB10.TransferBlocksMsb);
        break;
    case SCSIOP_READ12:
    case SCSIOP_WRITE12:
    case SCSIOP_VERIFY12:
        REVERSE_BYTES_4(lba, cdb->CDB12.LogicalBlock);
        REVERSE_BYTES_4(blocks, cdb->CDB12.TransferLength);
        break;
    case SCSIOP_READ16:
    case SCSIOP_WRITE16:
    case SCSIOP_VERIFY16:
        REVERSE_BYTES_8(lba, cdb->CDB16.LogicalBlock);
        REVERSE_BYTES_4(blocks, cdb->CDB16.TransferLength);
        break;
    }
}

static VOID
VDiskCopyOut(PUCHAR* buffer, ULONG* bufferSize, PVOID source, ULONG sourceSize, ULONG* returned)
{
    ULONG copySize;

    // Append a response fragment without exceeding the caller's allocation
    // length, updating both the current write pointer and the returned byte count.
    copySize = min(*bufferSize, sourceSize);
    if (copySize != 0) {
        StorPortCopyMemory(*buffer, source, copySize);
        *buffer += copySize;
        *bufferSize -= copySize;
        *returned += copySize;
    }
}

static VOID
VDiskFillModeHeader(PMODE_PARAMETER_HEADER header)
{
    header->ModeDataLength = sizeof(MODE_PARAMETER_HEADER) - sizeof(header->ModeDataLength);
    header->MediumType = DIRECT_ACCESS_DEVICE;
    header->DeviceSpecificParameter = 0;
    header->BlockDescriptorLength = 0;
}

static VOID
VDiskFillModeHeader10(PMODE_PARAMETER_HEADER10 header)
{
    USHORT dataSize;

    dataSize = sizeof(MODE_PARAMETER_HEADER10) - sizeof(header->ModeDataLength);
    REVERSE_BYTES_2(header->ModeDataLength, &dataSize);
    header->MediumType = DIRECT_ACCESS_DEVICE;
    header->DeviceSpecificParameter = 0;
}

static VOID
VDiskAddModePage(UCHAR pageCode, PUCHAR* buffer, ULONG* bufferSize, ULONG* pageSize, ULONG* returned)
{
    MODE_CACHING_PAGE caching;
    MODE_CONTROL_PAGE control;
    MODE_INFO_EXCEPTIONS exception;

    *pageSize = 0;
    // Synthesize only the mode pages that Windows typically asks a disk for.
    // Unsupported page codes simply leave pageSize at zero.
    if (pageCode == MODE_PAGE_CACHING) {
        RtlZeroMemory(&caching, sizeof(caching));
        caching.PageCode = MODE_PAGE_CACHING;
        caching.PageLength = sizeof(caching) - 2;
        caching.ReadDisableCache = 1;
        *pageSize = sizeof(caching);
        VDiskCopyOut(buffer, bufferSize, &caching, *pageSize, returned);
    }
    else if (pageCode == MODE_PAGE_CONTROL) {
        RtlZeroMemory(&control, sizeof(control));
        control.PageCode = MODE_PAGE_CONTROL;
        control.PageLength = sizeof(control) - 2;
        *pageSize = sizeof(control);
        VDiskCopyOut(buffer, bufferSize, &control, *pageSize, returned);
    }
    else if (pageCode == MODE_PAGE_FAULT_REPORTING) {
        RtlZeroMemory(&exception, sizeof(exception));
        exception.PageCode = MODE_PAGE_FAULT_REPORTING;
        exception.PageLength = sizeof(exception) - 2;
        exception.ReportMethod = 5;
        *pageSize = sizeof(exception);
        VDiskCopyOut(buffer, bufferSize, &exception, *pageSize, returned);
    }
}

static UCHAR
VDiskRequestSense(PVIRTUAL_DISK_SRB srb)
{
    CDB6_REQUEST_SENSE* request;
    SENSE_DATA_EX sense;
    ULONG copySize;

    request = (CDB6_REQUEST_SENSE*)srb->Cdb->AsByte;
    RtlZeroMemory(&sense, sizeof(sense));

    // This RAM disk does not keep deferred sense state, so explicit REQUEST SENSE
    // returns NO SENSE in either fixed or descriptor format.
    if (request->DescFormat) {
        sense.DescriptorData.ErrorCode = SCSI_SENSE_ERRORCODE_DESCRIPTOR_CURRENT;
        sense.DescriptorData.SenseKey = SCSI_SENSE_NO_SENSE;
        sense.DescriptorData.AdditionalSenseCode = SCSI_ADSENSE_NO_SENSE;
        copySize = sizeof(DESCRIPTOR_SENSE_DATA);
    }
    else {
        sense.FixedData.ErrorCode = SCSI_SENSE_ERRORCODE_FIXED_CURRENT;
        sense.FixedData.SenseKey = SCSI_SENSE_NO_SENSE;
        sense.FixedData.AdditionalSenseCode = SCSI_ADSENSE_NO_SENSE;
        copySize = sizeof(SENSE_DATA);
    }

    copySize = min(copySize, (ULONG)request->AllocationLength);
    copySize = min(copySize, srb->DataLength);
    StorPortCopyMemory(srb->DataBuffer, &sense, copySize);
    VDiskSetTransferLength(srb, copySize);
    return SRB_STATUS_SUCCESS;
}

static UCHAR
VDiskInquiryStandard(PVIRTUAL_DISK_SRB srb, ULONG* returned)
{
    PINQUIRYDATA inquiry;

    // Return standard INQUIRY data identifying the device as a connected
    // direct-access block device with the configured vendor/product strings.
    *returned = INQUIRYDATABUFFERSIZE;
    if (srb->DataBuffer == NULL || srb->DataLength < INQUIRYDATABUFFERSIZE) {
        return SRB_STATUS_DATA_OVERRUN;
    }

    inquiry = (PINQUIRYDATA)srb->DataBuffer;
    RtlZeroMemory(inquiry, srb->DataLength);
    inquiry->DeviceType = DIRECT_ACCESS_DEVICE;
    inquiry->DeviceTypeQualifier = DEVICE_CONNECTED;
    inquiry->Versions = 0x06;
    inquiry->ResponseDataFormat = 2;
    inquiry->AdditionalLength = INQUIRYDATABUFFERSIZE - 5;
    inquiry->CommandQueue = 1;
    inquiry->Wide32Bit = TRUE;
    StorPortCopyMemory(inquiry->VendorId, VDISK_VENDOR_ID, sizeof(VDISK_VENDOR_ID) - 1);
    StorPortCopyMemory(inquiry->ProductId, VDISK_PRODUCT_ID, sizeof(VDISK_PRODUCT_ID) - 1);
    StorPortCopyMemory(inquiry->ProductRevisionLevel, VDISK_REVISION_ID, sizeof(VDISK_REVISION_ID) - 1);
    return SRB_STATUS_SUCCESS;
}

static UCHAR
VDiskInquiryVpd(PVIRTUAL_DISK_SRB srb, ULONG* returned)
{
    UCHAR pageCode;
    ULONG pageSize;
    ULONG copySize;
    PUCHAR page;
    PVIRTUAL_DISK_EXTENSION disk;

    pageCode = srb->Cdb->CDB6INQUIRY.PageCode;
    disk = srb->Device;
    page = NULL;
    pageSize = 0;

    // Build the VPD pages used by Windows for discovery, stable identification,
    // transfer limits, and block-device characteristics.
    switch (pageCode) {
    case VPD_SUPPORTED_PAGES:
        pageSize = FIELD_OFFSET(VPD_SUPPORTED_PAGES_PAGE, SupportedPageList) + 5;
        if (StorPortAllocatePool(disk, pageSize, VDISK_TAG_VPD, (PVOID*)&page) != STOR_STATUS_SUCCESS) {
            return SRB_STATUS_INTERNAL_ERROR;
        }
        RtlZeroMemory(page, pageSize);
        ((PVPD_SUPPORTED_PAGES_PAGE)page)->DeviceType = DIRECT_ACCESS_DEVICE;
        ((PVPD_SUPPORTED_PAGES_PAGE)page)->DeviceTypeQualifier = DEVICE_CONNECTED;
        ((PVPD_SUPPORTED_PAGES_PAGE)page)->PageCode = VPD_SUPPORTED_PAGES;
        ((PVPD_SUPPORTED_PAGES_PAGE)page)->PageLength = 5;
        ((PVPD_SUPPORTED_PAGES_PAGE)page)->SupportedPageList[0] = VPD_SUPPORTED_PAGES;
        ((PVPD_SUPPORTED_PAGES_PAGE)page)->SupportedPageList[1] = VPD_SERIAL_NUMBER;
        ((PVPD_SUPPORTED_PAGES_PAGE)page)->SupportedPageList[2] = VPD_DEVICE_IDENTIFIERS;
        ((PVPD_SUPPORTED_PAGES_PAGE)page)->SupportedPageList[3] = VPD_BLOCK_LIMITS;
        ((PVPD_SUPPORTED_PAGES_PAGE)page)->SupportedPageList[4] = VPD_BLOCK_DEVICE_CHARACTERISTICS;
        break;
    case VPD_SERIAL_NUMBER:
        pageSize = sizeof(VPD_SERIAL_NUMBER_PAGE) + (ULONG)disk->SerialLength + 1;
        if (StorPortAllocatePool(disk, pageSize, VDISK_TAG_VPD, (PVOID*)&page) != STOR_STATUS_SUCCESS) {
            return SRB_STATUS_INTERNAL_ERROR;
        }
        RtlZeroMemory(page, pageSize);
        ((PVPD_SERIAL_NUMBER_PAGE)page)->DeviceType = DIRECT_ACCESS_DEVICE;
        ((PVPD_SERIAL_NUMBER_PAGE)page)->DeviceTypeQualifier = DEVICE_CONNECTED;
        ((PVPD_SERIAL_NUMBER_PAGE)page)->PageCode = VPD_SERIAL_NUMBER;
        ((PVPD_SERIAL_NUMBER_PAGE)page)->PageLength = (UCHAR)disk->SerialLength;
        StorPortCopyMemory(page + sizeof(VPD_SERIAL_NUMBER_PAGE), disk->Serial, disk->SerialLength);
        break;
    case VPD_DEVICE_IDENTIFIERS:
    {
        PVPD_IDENTIFICATION_DESCRIPTOR descriptor;
        ULONG vendorLength;
        ULONG identifierLength;

        vendorLength = sizeof(VDISK_VENDOR_ID) - 1;
        identifierLength = vendorLength + 1 + (ULONG)disk->SerialLength;
        pageSize = sizeof(VPD_IDENTIFICATION_PAGE) + sizeof(VPD_IDENTIFICATION_DESCRIPTOR) + identifierLength;
        if (StorPortAllocatePool(disk, pageSize, VDISK_TAG_VPD, (PVOID*)&page) != STOR_STATUS_SUCCESS) {
            return SRB_STATUS_INTERNAL_ERROR;
        }
        RtlZeroMemory(page, pageSize);
        ((PVPD_IDENTIFICATION_PAGE)page)->DeviceType = DIRECT_ACCESS_DEVICE;
        ((PVPD_IDENTIFICATION_PAGE)page)->DeviceTypeQualifier = DEVICE_CONNECTED;
        ((PVPD_IDENTIFICATION_PAGE)page)->PageCode = VPD_DEVICE_IDENTIFIERS;
        ((PVPD_IDENTIFICATION_PAGE)page)->PageLength =
            (UCHAR)(sizeof(VPD_IDENTIFICATION_DESCRIPTOR) + identifierLength);

        descriptor = (PVPD_IDENTIFICATION_DESCRIPTOR)((PVPD_IDENTIFICATION_PAGE)page)->Descriptors;
        descriptor->CodeSet = VpdCodeSetAscii;
        descriptor->IdentifierType = VpdIdentifierTypeVendorId;
        descriptor->Association = VpdAssocDevice;
        descriptor->IdentifierLength = (UCHAR)identifierLength;
        StorPortCopyMemory(descriptor->Identifier, VDISK_VENDOR_ID, vendorLength);
        StorPortCopyMemory(descriptor->Identifier + vendorLength, "_", 1);
        StorPortCopyMemory(descriptor->Identifier + vendorLength + 1, disk->Serial, disk->SerialLength);
        break;
    }
    case VPD_BLOCK_LIMITS:
    {
        ULONG maxTransfer;

        pageSize = sizeof(VPD_BLOCK_LIMITS_PAGE);
        if (StorPortAllocatePool(disk, pageSize, VDISK_TAG_VPD, (PVOID*)&page) != STOR_STATUS_SUCCESS) {
            return SRB_STATUS_INTERNAL_ERROR;
        }
        maxTransfer = VDISK_MAX_TRANSFER_SIZE;
        RtlZeroMemory(page, pageSize);
        ((PVPD_BLOCK_LIMITS_PAGE)page)->DeviceType = DIRECT_ACCESS_DEVICE;
        ((PVPD_BLOCK_LIMITS_PAGE)page)->DeviceTypeQualifier = DEVICE_CONNECTED;
        ((PVPD_BLOCK_LIMITS_PAGE)page)->PageCode = VPD_BLOCK_LIMITS;
        REVERSE_BYTES_2(((PVPD_BLOCK_LIMITS_PAGE)page)->PageLength, &pageSize);
        REVERSE_BYTES_4(((PVPD_BLOCK_LIMITS_PAGE)page)->MaximumTransferLength, &maxTransfer);
        REVERSE_BYTES_4(((PVPD_BLOCK_LIMITS_PAGE)page)->OptimalTransferLength, &maxTransfer);
        break;
    }
    case VPD_BLOCK_DEVICE_CHARACTERISTICS:
        pageSize = sizeof(VPD_BLOCK_DEVICE_CHARACTERISTICS_PAGE);
        if (StorPortAllocatePool(disk, pageSize, VDISK_TAG_VPD, (PVOID*)&page) != STOR_STATUS_SUCCESS) {
            return SRB_STATUS_INTERNAL_ERROR;
        }
        RtlZeroMemory(page, pageSize);
        ((PVPD_BLOCK_DEVICE_CHARACTERISTICS_PAGE)page)->DeviceType = DIRECT_ACCESS_DEVICE;
        ((PVPD_BLOCK_DEVICE_CHARACTERISTICS_PAGE)page)->DeviceTypeQualifier = DEVICE_CONNECTED;
        ((PVPD_BLOCK_DEVICE_CHARACTERISTICS_PAGE)page)->PageCode = VPD_BLOCK_DEVICE_CHARACTERISTICS;
        ((PVPD_BLOCK_DEVICE_CHARACTERISTICS_PAGE)page)->PageLength = (UCHAR)pageSize;
        ((PVPD_BLOCK_DEVICE_CHARACTERISTICS_PAGE)page)->MediumRotationRateLsb = 1;
        break;
    default:
        return SRB_STATUS_INVALID_REQUEST;
    }

    copySize = min(pageSize, srb->DataLength);
    StorPortCopyMemory(srb->DataBuffer, page, copySize);
    *returned = copySize;
    StorPortFreePool(disk, page);
    return SRB_STATUS_SUCCESS;
}

static UCHAR
VDiskInquiry(PVIRTUAL_DISK_SRB srb)
{
    ULONG returned;
    UCHAR status;

    returned = 0;
    // EVPD selects vital product data pages; otherwise only page zero is valid
    // for a standard INQUIRY request.
    if (srb->Cdb->CDB6INQUIRY3.EnableVitalProductData) {
        status = VDiskInquiryVpd(srb, &returned);
    }
    else if (srb->Cdb->CDB6INQUIRY3.PageCode != 0) {
        status = SRB_STATUS_ERROR;
    }
    else {
        status = VDiskInquiryStandard(srb, &returned);
    }

    VDiskSetTransferLength(srb, returned);
    return status;
}

static UCHAR
VDiskReadCapacity10(PVIRTUAL_DISK_SRB srb)
{
    ULONG returned;
    ULONG blockSize;
    ULONG lastLba32;

    RtlZeroMemory(srb->DataBuffer, srb->DataLength);
    blockSize = srb->Device->BytesPerBlock;
    returned = sizeof(READ_CAPACITY_DATA);

    // READ CAPACITY(10) can only report a 32-bit last LBA. If the virtual disk is
    // larger than that, return MAXULONG so callers can retry with READ CAPACITY(16).
    if (srb->DataLength < sizeof(READ_CAPACITY_DATA)) {
        VDiskSetTransferLength(srb, returned);
        return SRB_STATUS_DATA_OVERRUN;
    }

    lastLba32 = srb->Device->LastLba > MAXULONG ? MAXULONG : (ULONG)srb->Device->LastLba;
    REVERSE_BYTES(&((PREAD_CAPACITY_DATA)srb->DataBuffer)->LogicalBlockAddress, &lastLba32);
    REVERSE_BYTES(&((PREAD_CAPACITY_DATA)srb->DataBuffer)->BytesPerBlock, &blockSize);
    VDiskSetTransferLength(srb, returned);
    return SRB_STATUS_SUCCESS;
}

static UCHAR
VDiskReadCapacity16(PVIRTUAL_DISK_SRB srb)
{
    ULONG blockSize;
    ULONG returned;

    returned = sizeof(READ_CAPACITY16_DATA);
    if (srb->DataLength < returned) {
        VDiskSetTransferLength(srb, returned);
        return SRB_STATUS_DATA_OVERRUN;
    }

    RtlZeroMemory(srb->DataBuffer, srb->DataLength);
    blockSize = srb->Device->BytesPerBlock;
    // READ CAPACITY(16) carries a 64-bit last LBA, so it can report the full
    // virtual disk size without truncation.
    REVERSE_BYTES_QUAD(&((PREAD_CAPACITY16_DATA)srb->DataBuffer)->LogicalBlockAddress,
        &srb->Device->LastLba);
    REVERSE_BYTES(&((PREAD_CAPACITY16_DATA)srb->DataBuffer)->BytesPerBlock, &blockSize);
    VDiskSetTransferLength(srb, returned);
    return SRB_STATUS_SUCCESS;
}

static UCHAR
VDiskModeSense6(PVIRTUAL_DISK_SRB srb)
{
    PUCHAR buffer;
    ULONG bufferSize;
    ULONG pageSize;
    ULONG returned;
    PMODE_PARAMETER_HEADER header;

    if (srb->DataBuffer == NULL || srb->DataLength < sizeof(MODE_PARAMETER_HEADER)) {
        VDiskSetTransferLength(srb, sizeof(MODE_PARAMETER_HEADER));
        return SRB_STATUS_DATA_OVERRUN;
    }

    buffer = (PUCHAR)srb->DataBuffer;
    bufferSize = srb->DataLength;
    returned = 0;
    RtlZeroMemory(buffer, bufferSize);
    header = (PMODE_PARAMETER_HEADER)buffer;
    VDiskFillModeHeader(header);
    buffer += sizeof(MODE_PARAMETER_HEADER);
    bufferSize -= sizeof(MODE_PARAMETER_HEADER);
    returned += sizeof(MODE_PARAMETER_HEADER);

    // MODE_SENSE_RETURN_ALL concatenates each supported page after the 6-byte
    // mode parameter header and grows ModeDataLength by the full page sizes.
    if (srb->Cdb->MODE_SENSE.PageCode == MODE_SENSE_RETURN_ALL) {
        VDiskAddModePage(MODE_PAGE_CACHING, &buffer, &bufferSize, &pageSize, &returned);
        header->ModeDataLength += (UCHAR)pageSize;
        VDiskAddModePage(MODE_PAGE_CONTROL, &buffer, &bufferSize, &pageSize, &returned);
        header->ModeDataLength += (UCHAR)pageSize;
        VDiskAddModePage(MODE_PAGE_FAULT_REPORTING, &buffer, &bufferSize, &pageSize, &returned);
        header->ModeDataLength += (UCHAR)pageSize;
    }
    else {
        VDiskAddModePage(srb->Cdb->MODE_SENSE.PageCode, &buffer, &bufferSize, &pageSize, &returned);
        header->ModeDataLength += (UCHAR)pageSize;
    }

    VDiskSetTransferLength(srb, returned);
    return SRB_STATUS_SUCCESS;
}

static UCHAR
VDiskModeSense10(PVIRTUAL_DISK_SRB srb)
{
    PUCHAR buffer;
    ULONG bufferSize;
    ULONG pageSize;
    ULONG returned;
    ULONG modeDataSize;
    PMODE_PARAMETER_HEADER10 header;

    if (srb->DataBuffer == NULL || srb->DataLength < sizeof(MODE_PARAMETER_HEADER10)) {
        VDiskSetTransferLength(srb, sizeof(MODE_PARAMETER_HEADER10));
        return SRB_STATUS_DATA_OVERRUN;
    }

    buffer = (PUCHAR)srb->DataBuffer;
    bufferSize = srb->DataLength;
    returned = 0;
    modeDataSize = sizeof(MODE_PARAMETER_HEADER10) - sizeof(header->ModeDataLength);
    RtlZeroMemory(buffer, bufferSize);
    header = (PMODE_PARAMETER_HEADER10)buffer;
    VDiskFillModeHeader10(header);
    buffer += sizeof(MODE_PARAMETER_HEADER10);
    bufferSize -= sizeof(MODE_PARAMETER_HEADER10);
    returned += sizeof(MODE_PARAMETER_HEADER10);

    // MODE SENSE(10) uses a two-byte ModeDataLength field, so accumulate the
    // final payload length locally and write it in big-endian form at the end.
    if (srb->Cdb->MODE_SENSE.PageCode == MODE_SENSE_RETURN_ALL) {
        VDiskAddModePage(MODE_PAGE_CACHING, &buffer, &bufferSize, &pageSize, &returned);
        modeDataSize += pageSize;
        VDiskAddModePage(MODE_PAGE_CONTROL, &buffer, &bufferSize, &pageSize, &returned);
        modeDataSize += pageSize;
        VDiskAddModePage(MODE_PAGE_FAULT_REPORTING, &buffer, &bufferSize, &pageSize, &returned);
        modeDataSize += pageSize;
    }
    else {
        VDiskAddModePage(srb->Cdb->MODE_SENSE.PageCode, &buffer, &bufferSize, &pageSize, &returned);
        modeDataSize += pageSize;
    }

    REVERSE_BYTES_2(header->ModeDataLength, &modeDataSize);
    VDiskSetTransferLength(srb, returned);
    return SRB_STATUS_SUCCESS;
}

static UCHAR
VDiskReadWrite(PVIRTUAL_DISK_SRB srb, BOOLEAN write)
{
    ULONG64 lba;
    ULONG blocks;

    // After the CDB is decoded, all READ and WRITE variants share the same
    // backing-buffer copy implementation.
    VDiskParseReadWrite(srb->Cdb, &lba, &blocks);
    return VDiskCopy(srb->Device, lba, blocks, srb->DataBuffer, write);
}

static UCHAR
VDiskVerify(PVIRTUAL_DISK_SRB srb)
{
    ULONG64 lba;
    ULONG blocks;

    VDiskParseReadWrite(srb->Cdb, &lba, &blocks);
    // VERIFY checks that the requested LBA range exists. No data is transferred,
    // so the reported transfer length is zero.
    VDiskSetTransferLength(srb, 0);
    return VDiskIsValidRange(srb->Device, lba, blocks) ? SRB_STATUS_SUCCESS : SRB_STATUS_ERROR;
}

static UCHAR
VDiskHandleScsi(PVIRTUAL_DISK_SRB srb)
{
    // Dispatch SCSI operation codes to the small set of commands needed for a
    // functional virtual direct-access disk.
    switch (srb->Cdb->CDB6GENERIC.OperationCode) {
    case SCSIOP_TEST_UNIT_READY:
        return SRB_STATUS_SUCCESS;
    case SCSIOP_REQUEST_SENSE:
        return VDiskRequestSense(srb);
    case SCSIOP_INQUIRY:
        return VDiskInquiry(srb);
    case SCSIOP_READ6:
    case SCSIOP_READ:
    case SCSIOP_READ12:
    case SCSIOP_READ16:
        return VDiskReadWrite(srb, FALSE);
    case SCSIOP_WRITE6:
    case SCSIOP_WRITE:
    case SCSIOP_WRITE12:
    case SCSIOP_WRITE16:
        return VDiskReadWrite(srb, TRUE);
    case SCSIOP_VERIFY:
    case SCSIOP_VERIFY12:
    case SCSIOP_VERIFY16:
        return VDiskVerify(srb);
    case SCSIOP_READ_CAPACITY:
        return VDiskReadCapacity10(srb);
    case SCSIOP_READ_CAPACITY16:
        return VDiskReadCapacity16(srb);
    case SCSIOP_MODE_SENSE:
        return VDiskModeSense6(srb);
    case SCSIOP_MODE_SENSE10:
        return VDiskModeSense10(srb);
    case SCSIOP_SYNCHRONIZE_CACHE:
    case SCSIOP_SYNCHRONIZE_CACHE16:
        return SRB_STATUS_SUCCESS;
    default:
        return SRB_STATUS_INVALID_REQUEST;
    }
}

static UCHAR
VDiskHandlePnp(PVIRTUAL_DISK_SRB srb)
{
    ULONG flags;
    STOR_PNP_ACTION action;
    PUCHAR buffer;

    // PnP metadata can arrive through SRBEX data or through the legacy PnP SRB
    // layout. Decode both forms so the rest of the handler is format-neutral.
    if (srb->PnpData != NULL) {
        flags = srb->PnpData->SrbPnPFlags;
        action = srb->PnpData->PnPAction;
    }
    else {
        PSCSI_PNP_REQUEST_BLOCK pnp = (PSCSI_PNP_REQUEST_BLOCK)srb->Srb;
        flags = pnp->SrbPnPFlags;
        action = pnp->PnPAction;
    }

    switch (action) {
    case StorQueryCapabilities:
        // The device has no physical media or user-facing eject workflow, so mark
        // it as silent-install capable and safe for surprise removal.
        if ((flags & SRB_PNP_FLAGS_ADAPTER_REQUEST) != 0 || srb->DataBuffer == NULL) {
            return SRB_STATUS_INVALID_REQUEST;
        }

        buffer = (PUCHAR)srb->DataBuffer;
        if (srb->DataLength >= sizeof(STOR_DEVICE_CAPABILITIES_EX)) {
            PSTOR_DEVICE_CAPABILITIES_EX cap = (PSTOR_DEVICE_CAPABILITIES_EX)buffer;
            RtlZeroMemory(cap, sizeof(*cap));
            cap->Version = STOR_DEVICE_CAPABILITIES_EX_VERSION_1;
            cap->Size = sizeof(*cap);
            cap->SilentInstall = 1;
            cap->SurpriseRemovalOK = 1;
            cap->Address = srb->Lun;
            return SRB_STATUS_SUCCESS;
        }

        if (srb->DataLength >= sizeof(STOR_DEVICE_CAPABILITIES)) {
            PSTOR_DEVICE_CAPABILITIES cap = (PSTOR_DEVICE_CAPABILITIES)buffer;
            RtlZeroMemory(cap, sizeof(*cap));
            cap->Version = STOR_DEVICE_CAPABILITIES_EX_VERSION_1;
            cap->SilentInstall = 1;
            cap->SurpriseRemovalOK = 1;
            return SRB_STATUS_SUCCESS;
        }

        VDiskSetTransferLength(srb, sizeof(STOR_DEVICE_CAPABILITIES_EX));
        return SRB_STATUS_DATA_OVERRUN;
    case StorRemoveDevice:
    case StorSurpriseRemoval:
        return ((flags & SRB_PNP_FLAGS_ADAPTER_REQUEST) != 0) ?
            SRB_STATUS_SUCCESS : SRB_STATUS_INVALID_REQUEST;
    default:
        return SRB_STATUS_INVALID_REQUEST;
    }
}

ULONG
DriverEntry(PVOID DriverObject, PVOID RegistryPath)
{
    HW_INITIALIZATION_DATA init;

    // Validate the OS version, then describe this virtual miniport to Storport
    // by filling in every callback and capability field used by the driver.
    if (!VDiskIsSupportedOs()) {
        return STOR_STATUS_UNSUPPORTED_VERSION;
    }

    RtlZeroMemory(&init, sizeof(init));
    init.HwInitializationDataSize = sizeof(init);
    init.HwInitialize = VDiskHwInitialize;
    init.HwStartIo = VDiskHwStartIo;
#pragma warning(push)
#pragma warning(disable:4152)
    init.HwFindAdapter = VDiskHwFindAdapter;
#pragma warning(pop)
    init.HwResetBus = VDiskHwResetBus;
    init.HwAdapterControl = VDiskHwAdapterControl;
    init.HwUnitControl = VDiskHwUnitControl;
    init.HwTracingEnabled = VDiskHwTracingEnabled;
    init.HwCleanupTracing = VDiskHwCleanupTracing;
    init.HwFreeAdapterResources = VDiskHwFreeAdapterResources;
    init.HwProcessServiceRequest = VDiskHwProcessServiceRequest;
    init.HwCompleteServiceIrp = VDiskHwCompleteServiceIrp;
    init.AutoRequestSense = TRUE;
    init.NeedPhysicalAddresses = TRUE;
    init.AdapterInterfaceType = Internal;
    init.MapBuffers = STOR_MAP_NON_READ_WRITE_BUFFERS;
    init.TaggedQueuing = TRUE;
    init.MultipleRequestPerLu = TRUE;
    init.SrbTypeFlags = SRB_TYPE_FLAG_STORAGE_REQUEST_BLOCK;
    init.FeatureSupport = STOR_FEATURE_VIRTUAL_MINIPORT;
    init.DeviceExtensionSize = sizeof(VIRTUAL_DISK_EXTENSION);
    init.SrbExtensionSize = sizeof(VIRTUAL_DISK_SRB);

    return StorPortInitialize(DriverObject, RegistryPath, &init, NULL);
}

ULONG
VDiskHwFindAdapter(PVOID DeviceExtension, PVOID HwContext, PVOID BusInformation,
    PVOID LowerDevice, PCHAR ArgumentString,
    PPORT_CONFIGURATION_INFORMATION PortInfo, PBOOLEAN Reserved3)
{
    UNREFERENCED_PARAMETER(HwContext);
    UNREFERENCED_PARAMETER(BusInformation);
    UNREFERENCED_PARAMETER(LowerDevice);
    UNREFERENCED_PARAMETER(ArgumentString);
    UNREFERENCED_PARAMETER(Reserved3);

    if (!VDiskStart((PVIRTUAL_DISK_EXTENSION)DeviceExtension)) {
        return SP_RETURN_ERROR;
    }

    // Expose a single virtual bus with one target and one LUN. The limits here
    // must match the backing buffer and the SCSI responses generated above.
    PortInfo->MaximumTransferLength = VDISK_MAX_TRANSFER_SIZE;
    PortInfo->NumberOfPhysicalBreaks = VDISK_MAX_TRANSFER_PAGES;
    PortInfo->AlignmentMask = FILE_LONG_ALIGNMENT;
    PortInfo->InitiatorBusId[0] = 1;
    PortInfo->CachesData = FALSE;
    PortInfo->MapBuffers = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
    PortInfo->MaximumNumberOfTargets = 1;
    PortInfo->SrbType = SRB_TYPE_STORAGE_REQUEST_BLOCK;
    PortInfo->DeviceExtensionSize = sizeof(VIRTUAL_DISK_EXTENSION);
    PortInfo->SrbExtensionSize = sizeof(VIRTUAL_DISK_SRB);
    PortInfo->MaximumNumberOfLogicalUnits = VDISK_SUPPORTED_LUNS;
    PortInfo->SynchronizationModel = StorSynchronizeFullDuplex;
    PortInfo->InterruptSynchronizationMode = InterruptSupportNone;
    PortInfo->VirtualDevice = TRUE;
    PortInfo->MaxIOsPerLun = VDISK_MAX_IO_PER_LUN;
    PortInfo->MaxNumberOfIO = VDISK_MAX_IO_PER_LUN * VDISK_SUPPORTED_LUNS;
    PortInfo->NumberOfBuses = 1;
    PortInfo->ScatterGather = TRUE;
    PortInfo->Master = TRUE;
    PortInfo->AddressType = STORAGE_ADDRESS_TYPE_BTL8;
    PortInfo->Dma64BitAddresses = SCSI_DMA64_MINIPORT_FULL64BIT_SUPPORTED;
    PortInfo->RequestedDumpBufferSize = 0;
    PortInfo->FeatureSupport = 0;
    return SP_RETURN_FOUND;
}

BOOLEAN
VDiskHwInitialize(PVOID DeviceExtension)
{
    PERF_CONFIGURATION_DATA query;
    PERF_CONFIGURATION_DATA set;

    RtlZeroMemory(&query, sizeof(query));
    query.Version = STOR_PERF_VERSION_5;
    query.Size = sizeof(query);
    // Query Storport for supported performance features and enable only the
    // flags that this OS reports as available.
    if (StorPortInitializePerfOpts(DeviceExtension, TRUE, &query) == STOR_STATUS_SUCCESS) {
        RtlZeroMemory(&set, sizeof(set));
        set.Version = STOR_PERF_VERSION_5;
        set.Size = sizeof(set);
        if ((query.Flags & STOR_PERF_CONCURRENT_CHANNELS) != 0) {
            set.Flags |= STOR_PERF_CONCURRENT_CHANNELS;
            set.ConcurrentChannels = KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);
        }
        if ((query.Flags & STOR_PERF_NO_SGL) != 0) {
            set.Flags |= STOR_PERF_NO_SGL;
        }
        if ((query.Flags & STOR_PERF_DPC_REDIRECTION_CURRENT_CPU) != 0) {
            set.Flags |= STOR_PERF_DPC_REDIRECTION_CURRENT_CPU;
        }
        if ((query.Flags & STOR_PERF_DPC_REDIRECTION) != 0) {
            set.Flags |= STOR_PERF_DPC_REDIRECTION;
        }
        StorPortInitializePerfOpts(DeviceExtension, FALSE, &set);
    }

    StorPortEnablePassiveInitialization(DeviceExtension, VDiskHwPassiveInitialize);
    return TRUE;
}

BOOLEAN
VDiskHwPassiveInitialize(PVOID DeviceExtension)
{
    PVIRTUAL_DISK_EXTENSION disk;

    disk = (PVIRTUAL_DISK_EXTENSION)DeviceExtension;
    // Device objects are retrieved during passive initialization, where it is
    // safe to touch objects that should not be queried at higher IRQL.
    StorPortGetDeviceObjects(disk, (PVOID*)&disk->Fdo, (PVOID*)&disk->Pdo,
        (PVOID*)&disk->LowerDevice);
    if (disk->Fdo != NULL) {
        disk->Driver = disk->Fdo->DriverObject;
    }
    return TRUE;
}

BOOLEAN
VDiskHwStartIo(PVOID DeviceExtension, PSCSI_REQUEST_BLOCK Srb)
{
    PVIRTUAL_DISK_SRB srb;
    UCHAR status;

    srb = VDiskGetSrb((PSTORAGE_REQUEST_BLOCK)Srb, DeviceExtension);
    // Route each SRB function to its handler. All currently implemented paths
    // complete synchronously unless a handler explicitly returns PENDING.
    switch (srb->Function) {
    case SRB_FUNCTION_EXECUTE_SCSI:
        status = VDiskHandleScsi(srb);
        break;
    case SRB_FUNCTION_PNP:
        status = VDiskHandlePnp(srb);
        break;
    case SRB_FUNCTION_FLUSH:
    case SRB_FUNCTION_SHUTDOWN:
        status = SRB_STATUS_SUCCESS;
        break;
    case SRB_FUNCTION_FLUSH_QUEUE:
        status = SRB_STATUS_REQUEST_FLUSHED;
        break;
    default:
        status = SRB_STATUS_INVALID_REQUEST;
        break;
    }

    if (status != SRB_STATUS_PENDING) {
        VDiskCompleteSrb(srb, status);
    }
    return TRUE;
}

BOOLEAN
VDiskHwResetBus(PVOID DeviceExtension, ULONG PathId)
{
    UNREFERENCED_PARAMETER(DeviceExtension);
    UNREFERENCED_PARAMETER(PathId);
    return TRUE;
}

SCSI_ADAPTER_CONTROL_STATUS
VDiskHwAdapterControl(PVOID DeviceExtension, SCSI_ADAPTER_CONTROL_TYPE ControlType, PVOID Parameters)
{
    PSCSI_SUPPORTED_CONTROL_TYPE_LIST list;

    UNREFERENCED_PARAMETER(DeviceExtension);
    // Report which adapter-level control operations this miniport accepts, then
    // acknowledge stop/restart notifications without additional state changes.
    switch (ControlType) {
    case ScsiQuerySupportedControlTypes:
        list = (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;
        list->SupportedTypeList[ScsiQuerySupportedControlTypes] = TRUE;
        if (list->MaxControlType >= (ULONG)ScsiStopAdapter) {
            list->SupportedTypeList[ScsiStopAdapter] = TRUE;
        }
        if (list->MaxControlType >= (ULONG)ScsiRestartAdapter) {
            list->SupportedTypeList[ScsiRestartAdapter] = TRUE;
        }
        return ScsiAdapterControlSuccess;
    case ScsiStopAdapter:
    case ScsiRestartAdapter:
        return ScsiAdapterControlSuccess;
    default:
        return ScsiAdapterControlUnsuccessful;
    }
}

VOID
VDiskHwFreeAdapterResources(PVOID DeviceExtension)
{
    // Storport calls this when adapter resources are being released; free the
    // volatile backing store owned by the device extension.
    VDiskStop((PVIRTUAL_DISK_EXTENSION)DeviceExtension);
}

VOID
VDiskHwProcessServiceRequest(PVOID DeviceExtension, PVOID Irp)
{
    PIRP irp;

    // This sample does not implement private service IRPs. Complete the request
    // explicitly as unsupported so callers are not left waiting.
    irp = (PIRP)Irp;
    irp->IoStatus.Information = 0;
    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    StorPortCompleteServiceIrp(DeviceExtension, irp);
}

VOID
VDiskHwCompleteServiceIrp(PVOID DeviceExtension)
{
    UNREFERENCED_PARAMETER(DeviceExtension);
}

SCSI_UNIT_CONTROL_STATUS
VDiskHwUnitControl(PVOID DeviceExtension, SCSI_UNIT_CONTROL_TYPE ControlType, PVOID Parameters)
{
    PSCSI_SUPPORTED_CONTROL_TYPE_LIST list;

    UNREFERENCED_PARAMETER(DeviceExtension);
    // Unit-level start, power, and removal notifications do not require extra
    // per-LUN state for this one-LUN RAM disk, so acknowledge the supported ones.
    switch (ControlType) {
    case ScsiQuerySupportedUnitControlTypes:
        list = (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;
        list->SupportedTypeList[ScsiQuerySupportedUnitControlTypes] = TRUE;
        if (list->MaxControlType >= (ULONG)ScsiUnitStart) {
            list->SupportedTypeList[ScsiUnitStart] = TRUE;
        }
        if (list->MaxControlType >= (ULONG)ScsiUnitPower) {
            list->SupportedTypeList[ScsiUnitPower] = TRUE;
        }
        if (list->MaxControlType >= (ULONG)ScsiUnitRemove) {
            list->SupportedTypeList[ScsiUnitRemove] = TRUE;
        }
        if (list->MaxControlType >= (ULONG)ScsiUnitSurpriseRemoval) {
            list->SupportedTypeList[ScsiUnitSurpriseRemoval] = TRUE;
        }
        return ScsiUnitControlSuccess;
    case ScsiUnitStart:
    case ScsiUnitPower:
    case ScsiUnitRemove:
    case ScsiUnitSurpriseRemoval:
        return ScsiUnitControlSuccess;
    default:
        return ScsiUnitControlUnsuccessful;
    }
}

VOID
VDiskHwTracingEnabled(PVOID DeviceExtension, BOOLEAN Enabled)
{
    // No ETW tracing state is allocated by this miniport, so the notification is
    // intentionally consumed without side effects.
    UNREFERENCED_PARAMETER(DeviceExtension);
    UNREFERENCED_PARAMETER(Enabled);
}

VOID
VDiskHwCleanupTracing(PVOID DeviceExtension)
{
    // Matching cleanup hook for tracing. There are no tracing resources to free.
    UNREFERENCED_PARAMETER(DeviceExtension);
}
