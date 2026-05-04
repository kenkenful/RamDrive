#include "VirtualDisk.h"

#define VDISK_REG_DISK_SIZE "DiskSize"
#define VDISK_REG_BLOCK_SIZE "BlockSize"
#define VDISK_DBG_PREFIX "VirtualDisk: "

// ディスクリプタ形式ビットを確認するための、最小限の REQUEST SENSE(6) CDB 定義です。
// このプロジェクトで使う WDK ヘッダーには扱いやすい型定義がないため、ここで定義します。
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

    // このドライバーは Storport の仮想ミニポート経路と SRB ヘルパー関数に依存するため、
    // Windows 8 より古い OS は早い段階で拒否します。
    RtlZeroMemory(&version, sizeof(version));
    version.dwOSVersionInfoSize = sizeof(version);
    return NT_SUCCESS(RtlGetVersion(&version)) && version.dwMajorVersion >= 8;
}

static VOID
VDiskSetSize(PVIRTUAL_DISK_EXTENSION disk, ULONG64 diskBytes, ULONG blockBytes)
{
    // 容量に関係するフィールドをまとめて同期します。SCSI の容量コマンドは最後の有効 LBA を返しますが、
    // 内部の範囲チェックではブロック数のほうが扱いやすいため、両方を保持します。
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
    DbgPrint(VDISK_DBG_PREFIX "VDiskLoadRegistry: default DiskBytes=%I64u BlockSize=%lu\n",
        disk->DiskBytes, disk->BytesPerBlock);

    // まず安全な既定値を設定し、必要に応じてドライバーの Parameters レジストリキーで上書きします。
    // DiskSize は MB 単位、BlockSize はバイト単位です。
    bufferSize = sizeof(ULONG);
    buffer = StorPortAllocateRegistryBuffer(disk, &bufferSize);
    if (buffer == NULL) {
        DbgPrint(VDISK_DBG_PREFIX "VDiskLoadRegistry: StorPortAllocateRegistryBuffer failed\n");
        return;
    }

    diskMb = 0;
    blockSize = 0;

    RtlZeroMemory(buffer, bufferSize);
    readSize = bufferSize;
    if (StorPortRegistryRead(disk, (PUCHAR)VDISK_REG_DISK_SIZE, TRUE,
        MINIPORT_REG_DWORD, buffer, &readSize)) {
        StorPortCopyMemory(&diskMb, buffer, sizeof(diskMb));
        DbgPrint(VDISK_DBG_PREFIX "VDiskLoadRegistry: DiskSize=%lu MB\n", diskMb);
    }
    else {
        DbgPrint(VDISK_DBG_PREFIX "VDiskLoadRegistry: DiskSize not found, using default\n");
    }

    RtlZeroMemory(buffer, bufferSize);
    readSize = bufferSize;
    if (StorPortRegistryRead(disk, (PUCHAR)VDISK_REG_BLOCK_SIZE, TRUE,
        MINIPORT_REG_DWORD, buffer, &readSize)) {
        StorPortCopyMemory(&blockSize, buffer, sizeof(blockSize));
        DbgPrint(VDISK_DBG_PREFIX "VDiskLoadRegistry: BlockSize=%lu bytes\n", blockSize);
    }
    else {
        DbgPrint(VDISK_DBG_PREFIX "VDiskLoadRegistry: BlockSize not found, using default\n");
    }

    if (blockSize != 512 && blockSize != 4096) {
        DbgPrint(VDISK_DBG_PREFIX "VDiskLoadRegistry: unsupported BlockSize=%lu, fallback=%lu\n",
            blockSize, VDISK_DEFAULT_BLOCK_SIZE);
        blockSize = VDISK_DEFAULT_BLOCK_SIZE;
    }

    if (diskMb == 0) {
        DbgPrint(VDISK_DBG_PREFIX "VDiskLoadRegistry: DiskSize is zero, fallback=%lu MB\n",
            VDISK_DEFAULT_DISK_MB);
        diskMb = VDISK_DEFAULT_DISK_MB;
    }

    VDiskSetSize(disk, (ULONG64)diskMb * VDISK_MB, blockSize);
    DbgPrint(VDISK_DBG_PREFIX "VDiskLoadRegistry: final DiskBytes=%I64u BlockSize=%lu BlockCount=%I64u LastLba=%I64u\n",
        disk->DiskBytes, disk->BytesPerBlock, disk->BlockCount, disk->LastLba);
    StorPortFreeRegistryBuffer(disk, buffer);
}

static BOOLEAN
VDiskStart(PVIRTUAL_DISK_EXTENSION disk)
{
    ULONG status;

    DbgPrint(VDISK_DBG_PREFIX "VDiskStart: enter\n");

    // 先に安定した識別情報を初期化し、要求されたジオメトリを読み込み、
    // 仮想ディスク全体の実体になる RAM バッファを確保します。
    RtlStringCbCopyA((NTSTRSAFE_PSTR)disk->Serial, sizeof(disk->Serial), VDISK_DISK_SERIAL);
    RtlStringCbLengthA((STRSAFE_PCNZCH)disk->Serial, sizeof(disk->Serial), &disk->SerialLength);
    VDiskLoadRegistry(disk);

    status = StorPortAllocatePool(disk, (ULONG)disk->DiskBytes, VDISK_TAG_DISK, (PVOID*)&disk->Disk);
    if (status != STOR_STATUS_SUCCESS) {
        DbgPrint(VDISK_DBG_PREFIX "VDiskStart: StorPortAllocatePool failed status=%lu DiskBytes=%I64u\n",
            status, disk->DiskBytes);
        disk->Disk = NULL;
        return FALSE;
    }

    RtlZeroMemory(disk->Disk, (SIZE_T)disk->DiskBytes);
    DbgPrint(VDISK_DBG_PREFIX "VDiskStart: success Disk=%p DiskBytes=%I64u BlockSize=%lu\n",
        disk->Disk, disk->DiskBytes, disk->BytesPerBlock);
    return TRUE;
}

static VOID
VDiskStop(PVIRTUAL_DISK_EXTENSION disk)
{
    DbgPrint(VDISK_DBG_PREFIX "VDiskStop: Disk=%p\n", disk->Disk);

    // Storport がアダプターインスタンスを破棄するときに、バッキングストアを解放します。
    // このディスクは揮発性なので、フラッシュや永続化の処理は不要です。
    if (disk->Disk != NULL) {
        StorPortFreePool(disk, disk->Disk);
        disk->Disk = NULL;
    }
}

static BOOLEAN
VDiskIsValidRange(PVIRTUAL_DISK_EXTENSION disk, ULONG64 lba, ULONG blocks)
{
    // SCSI では 0 ブロック転送は有効で、バッキングバッファに触れず成功させます。
    // 0 以外の転送は、要求範囲全体がディスク内に収まっている必要があります。
    return blocks == 0 || (lba < disk->BlockCount && blocks <= disk->BlockCount - lba);
}

static UCHAR
VDiskCopy(PVIRTUAL_DISK_EXTENSION disk, ULONG64 lba, ULONG blocks, PVOID buffer, BOOLEAN write)
{
    ULONG64 offset;
    ULONG bytes;

    // LBA 範囲をバイト範囲へ変換し、SRB のデータバッファと RAM ディスクの間でコピーします。
    // オフセット計算の前に範囲チェックを済ませます。
    if (buffer == NULL || !VDiskIsValidRange(disk, lba, blocks)) {
        DbgPrint(VDISK_DBG_PREFIX "VDiskCopy: invalid %s lba=%I64u blocks=%lu buffer=%p BlockCount=%I64u\n",
            write ? "WRITE" : "READ", lba, blocks, buffer, disk->BlockCount);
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

    // Storport は要求ごとのミニポートコンテキスト領域を提供します。
    // コマンドハンドラーが必要とする SRB フィールドを取り出して保存します。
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

    // 失敗したコマンドには、固定形式の簡単な ILLEGAL REQUEST センスバッファを返します。
    // これにより、ポートドライバーやクラスドライバーが扱えるエラー情報を受け取れます。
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
    DbgPrint(VDISK_DBG_PREFIX "VDiskCompleteSrb: Function=0x%lx Op=0x%02x Status=0x%02x DataLength=%lu\n",
        srb->Function, srb->Cdb != NULL ? srb->Cdb->AsByte[0] : 0, srbStatus, srb->DataLength);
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

    // READ/WRITE/VERIFY の各 CDB 形式から LBA と転送ブロック数を取り出します。
    // SCSI の複数バイトフィールドはビッグエンディアンなので、バイト順を変換します。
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

    // 呼び出し元の割り当て長を超えない範囲で応答断片を追加します。
    // 現在の書き込み位置と、返却済みバイト数の両方を更新します。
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
    // Windows がディスクに対して通常問い合わせるモードページだけを生成します。
    // 未対応のページコードでは pageSize を 0 のままにします。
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

    // この RAM ディスクは遅延センス状態を保持しないため、明示的な REQUEST SENSE には
    // 固定形式でもディスクリプタ形式でも NO SENSE を返します。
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

    // 標準 INQUIRY データを返し、このデバイスを接続済みの直接アクセス型ブロックデバイスとして示します。
    // ベンダー名や製品名には設定済みの文字列を使います。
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

    // Windows が検出、安定した識別、転送制限、ブロックデバイス特性の確認に使う
    // VPD ページを組み立てます。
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
    // EVPD が指定されている場合は VPD ページを返します。
    // それ以外の標準 INQUIRY では、ページ 0 だけが有効です。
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

    // READ CAPACITY(10) は 32 ビットの最終 LBA しか返せません。
    // 仮想ディスクがそれより大きい場合は MAXULONG を返し、呼び出し元に READ CAPACITY(16) を試させます。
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
    // READ CAPACITY(16) は 64 ビットの最終 LBA を持つため、
    // 仮想ディスク全体のサイズを切り詰めずに返せます。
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

    // MODE_SENSE_RETURN_ALL では、6 バイトのモードパラメータヘッダーの後ろに
    // 対応ページを連結し、ModeDataLength を各ページ全体のサイズ分だけ増やします。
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

    // MODE SENSE(10) の ModeDataLength は 2 バイトなので、
    // 最終的なペイロード長をローカルで積算し、最後にビッグエンディアン形式で書き込みます。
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

    // CDB を解析した後は、READ/WRITE の各形式で同じバッキングバッファコピー処理を使います。
    VDiskParseReadWrite(srb->Cdb, &lba, &blocks);
    DbgPrint(VDISK_DBG_PREFIX "VDiskReadWrite: %s Op=0x%02x Lba=%I64u Blocks=%lu DataLength=%lu\n",
        write ? "WRITE" : "READ", srb->Cdb->AsByte[0], lba, blocks, srb->DataLength);
    return VDiskCopy(srb->Device, lba, blocks, srb->DataBuffer, write);
}

static UCHAR
VDiskVerify(PVIRTUAL_DISK_SRB srb)
{
    ULONG64 lba;
    ULONG blocks;

    VDiskParseReadWrite(srb->Cdb, &lba, &blocks);
    DbgPrint(VDISK_DBG_PREFIX "VDiskVerify: Op=0x%02x Lba=%I64u Blocks=%lu\n",
        srb->Cdb->AsByte[0], lba, blocks);
    // VERIFY は要求された LBA 範囲が存在するかだけを確認します。
    // データ転送は行わないため、報告する転送長は 0 です。
    VDiskSetTransferLength(srb, 0);
    return VDiskIsValidRange(srb->Device, lba, blocks) ? SRB_STATUS_SUCCESS : SRB_STATUS_ERROR;
}

static UCHAR
VDiskHandleScsi(PVIRTUAL_DISK_SRB srb)
{
    DbgPrint(VDISK_DBG_PREFIX "VDiskHandleScsi: Op=0x%02x Target=%lu Lun=%lu DataLength=%lu\n",
        srb->Cdb->CDB6GENERIC.OperationCode, srb->Target, srb->Lun, srb->DataLength);

    // SCSI オペレーションコードを、仮想の直接アクセスディスクとして動作するために必要な
    // 最小限のコマンドハンドラーへ振り分けます。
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

    // PnP メタデータは SRBEX データ、または従来の PnP SRB レイアウトで届く可能性があります。
    // どちらの形式もここで読み取り、以降の処理を形式に依存しない形にします。
    if (srb->PnpData != NULL) {
        flags = srb->PnpData->SrbPnPFlags;
        action = srb->PnpData->PnPAction;
    }
    else {
        PSCSI_PNP_REQUEST_BLOCK pnp = (PSCSI_PNP_REQUEST_BLOCK)srb->Srb;
        flags = pnp->SrbPnPFlags;
        action = pnp->PnPAction;
    }

    DbgPrint(VDISK_DBG_PREFIX "VDiskHandlePnp: Action=%lu Flags=0x%lx DataLength=%lu\n",
        action, flags, srb->DataLength);

    switch (action) {
    case StorQueryCapabilities:
        // このデバイスには物理メディアやユーザー操作の取り出し手順がないため、
        // サイレントインストール可能かつサプライズリムーブ可能として扱います。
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
    ULONG status;

    DbgPrint(VDISK_DBG_PREFIX "DriverEntry: enter DriverObject=%p RegistryPath=%p\n",
        DriverObject, RegistryPath);

    // OS バージョンを確認してから、このドライバーが使うコールバックと機能フィールドを埋め、
    // 仮想ミニポートとして Storport に登録します。
    if (!VDiskIsSupportedOs()) {
        DbgPrint(VDISK_DBG_PREFIX "DriverEntry: unsupported OS\n");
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

    status = StorPortInitialize(DriverObject, RegistryPath, &init, NULL);
    DbgPrint(VDISK_DBG_PREFIX "DriverEntry: StorPortInitialize status=%lu\n", status);
    return status;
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

    DbgPrint(VDISK_DBG_PREFIX "VDiskHwFindAdapter: enter DeviceExtension=%p\n", DeviceExtension);

    if (!VDiskStart((PVIRTUAL_DISK_EXTENSION)DeviceExtension)) {
        DbgPrint(VDISK_DBG_PREFIX "VDiskHwFindAdapter: VDiskStart failed\n");
        return SP_RETURN_ERROR;
    }

    // 1 つのターゲットと 1 つの LUN を持つ単一の仮想バスとして公開します。
    // ここで指定する制限値は、バッキングバッファや上で生成する SCSI 応答と一致している必要があります。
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
    DbgPrint(VDISK_DBG_PREFIX "VDiskHwFindAdapter: found MaxTransfer=%lu Luns=%lu MaxIO=%lu\n",
        PortInfo->MaximumTransferLength, PortInfo->MaximumNumberOfLogicalUnits, PortInfo->MaxNumberOfIO);
    return SP_RETURN_FOUND;
}

BOOLEAN
VDiskHwInitialize(PVOID DeviceExtension)
{
    PERF_CONFIGURATION_DATA query;
    PERF_CONFIGURATION_DATA set;

    DbgPrint(VDISK_DBG_PREFIX "VDiskHwInitialize: enter DeviceExtension=%p\n", DeviceExtension);

    RtlZeroMemory(&query, sizeof(query));
    query.Version = STOR_PERF_VERSION_5;
    query.Size = sizeof(query);
    // Storport に対応しているパフォーマンス機能を問い合わせ、
    // この OS が利用可能と返したフラグだけを有効にします。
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
        DbgPrint(VDISK_DBG_PREFIX "VDiskHwInitialize: perf flags enabled=0x%lx channels=%lu\n",
            set.Flags, set.ConcurrentChannels);
    }

    StorPortEnablePassiveInitialization(DeviceExtension, VDiskHwPassiveInitialize);
    DbgPrint(VDISK_DBG_PREFIX "VDiskHwInitialize: passive initialization enabled\n");
    return TRUE;
}

BOOLEAN
VDiskHwPassiveInitialize(PVOID DeviceExtension)
{
    PVIRTUAL_DISK_EXTENSION disk;

    disk = (PVIRTUAL_DISK_EXTENSION)DeviceExtension;
    // デバイスオブジェクトは passive 初期化中に取得します。
    // 高い IRQL では触れるべきでないオブジェクトも、この段階なら安全に参照できます。
    StorPortGetDeviceObjects(disk, (PVOID*)&disk->Fdo, (PVOID*)&disk->Pdo,
        (PVOID*)&disk->LowerDevice);
    if (disk->Fdo != NULL) {
        disk->Driver = disk->Fdo->DriverObject;
    }
    DbgPrint(VDISK_DBG_PREFIX "VDiskHwPassiveInitialize: Fdo=%p Pdo=%p Lower=%p Driver=%p\n",
        disk->Fdo, disk->Pdo, disk->LowerDevice, disk->Driver);
    return TRUE;
}

BOOLEAN
VDiskHwStartIo(PVOID DeviceExtension, PSCSI_REQUEST_BLOCK Srb)
{
    PVIRTUAL_DISK_SRB srb;
    UCHAR status;

    srb = VDiskGetSrb((PSTORAGE_REQUEST_BLOCK)Srb, DeviceExtension);
    DbgPrint(VDISK_DBG_PREFIX "VDiskHwStartIo: Function=0x%lx Target=%lu Lun=%lu DataLength=%lu\n",
        srb->Function, srb->Target, srb->Lun, srb->DataLength);
    // SRB 関数ごとに対応するハンドラーへ振り分けます。
    // 現在実装されている経路は、ハンドラーが明示的に PENDING を返さない限り同期的に完了します。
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
    DbgPrint(VDISK_DBG_PREFIX "VDiskHwAdapterControl: ControlType=%lu\n", ControlType);
    // このミニポートが受け付けるアダプター単位の制御操作を報告します。
    // 停止や再開の通知は追加の状態変更なしで成功として扱います。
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
    DbgPrint(VDISK_DBG_PREFIX "VDiskHwFreeAdapterResources: DeviceExtension=%p\n", DeviceExtension);

    // アダプターリソースが解放されるときに Storport から呼び出されます。
    // デバイス拡張が所有する揮発性のバッキングストアを解放します。
    VDiskStop((PVIRTUAL_DISK_EXTENSION)DeviceExtension);
}

VOID
VDiskHwProcessServiceRequest(PVOID DeviceExtension, PVOID Irp)
{
    PIRP irp;

    // このサンプルではプライベートサービス IRP を実装していません。
    // 呼び出し元を待たせないよう、未対応として明示的に完了します。
    DbgPrint(VDISK_DBG_PREFIX "VDiskHwProcessServiceRequest: unsupported Irp=%p\n", Irp);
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
    DbgPrint(VDISK_DBG_PREFIX "VDiskHwUnitControl: ControlType=%lu\n", ControlType);
    // この 1 LUN の RAM ディスクでは、ユニット単位の開始、電源、削除通知に
    // 追加の LUN 別状態は不要です。対応している通知は成功として返します。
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
    DbgPrint(VDISK_DBG_PREFIX "VDiskHwTracingEnabled: Enabled=%u\n", Enabled);

    // このミニポートでは ETW トレース状態を割り当てないため、
    // 通知は副作用なしで受け取るだけにします。
    UNREFERENCED_PARAMETER(DeviceExtension);
    UNREFERENCED_PARAMETER(Enabled);
}

VOID
VDiskHwCleanupTracing(PVOID DeviceExtension)
{
    DbgPrint(VDISK_DBG_PREFIX "VDiskHwCleanupTracing: DeviceExtension=%p\n", DeviceExtension);

    // トレース用の対応するクリーンアップフックです。解放すべきトレースリソースはありません。
    UNREFERENCED_PARAMETER(DeviceExtension);
}
