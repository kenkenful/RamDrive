#pragma once

#include <wdm.h>
#include <storport.h>
#include <srbhelper.h>
#include <ntstrsafe.h>

#define VDISK_KB                  1024UL
#define VDISK_MB                  (1024UL * 1024UL)
#define VDISK_MAX_TRANSFER_PAGES  256UL
#define VDISK_MAX_TRANSFER_SIZE   (VDISK_MAX_TRANSFER_PAGES * PAGE_SIZE)
#define VDISK_SUPPORTED_LUNS      1UL
#define VDISK_MAX_IO_PER_LUN      1024UL
#define VDISK_DEFAULT_BLOCK_SIZE  4096UL
#define VDISK_DEFAULT_DISK_MB     128UL
#define VDISK_DEFAULT_DISK_BYTES  (VDISK_DEFAULT_DISK_MB * VDISK_MB)
#define VDISK_SERIAL_SIZE         32
#define VDISK_VENDOR_ID           "VDISK"
#define VDISK_PRODUCT_ID          "VDISK"
#define VDISK_REVISION_ID         "0100"
#define VDISK_DISK_SERIAL         "1645017030"

#define VDISK_TAG_DISK            (ULONG)'DCPS'
#define VDISK_TAG_VPD             (ULONG)'VCPS'

// Per-adapter state allocated by Storport for this virtual miniport.
// The extension owns the in-memory disk buffer and the geometry values that are
// reported back through SCSI capacity and inquiry-style commands.
typedef struct _VIRTUAL_DISK_EXTENSION {
    PDEVICE_OBJECT Fdo;
    PDEVICE_OBJECT Pdo;
    PDEVICE_OBJECT LowerDevice;
    PDRIVER_OBJECT Driver;

    // Identification fields returned by INQUIRY/VPD, plus the RAM buffer that
    // backs all READ and WRITE commands.
    UCHAR Serial[VDISK_SERIAL_SIZE];
    SIZE_T SerialLength;
    PUCHAR Disk;

    // LBA geometry used by SCSI commands. LastLba is cached because capacity
    // responses return the final usable block, not the total block count.
    ULONG64 DiskBytes;
    ULONG BytesPerBlock;
    ULONG64 BlockCount;
    ULONG64 LastLba;
} VIRTUAL_DISK_EXTENSION, * PVIRTUAL_DISK_EXTENSION;

// Per-request context stored in the SRB miniport context area.
// It normalizes access to SRB fields so the command handlers do not repeatedly
// call the SRB helper APIs.
typedef struct _VIRTUAL_DISK_SRB {
    PVIRTUAL_DISK_EXTENSION Device;
    PSTORAGE_REQUEST_BLOCK Srb;
    ULONG Function;
    PCDB Cdb;
    PSRBEX_DATA_PNP PnpData;
    PVOID DataBuffer;
    ULONG DataLength;
    ULONG Target;
    ULONG Lun;
} VIRTUAL_DISK_SRB, * PVIRTUAL_DISK_SRB;

EXTERN_C_START

// Storport miniport entry point and callback declarations registered from
// DriverEntry.
sp_DRIVER_INITIALIZE DriverEntry;
HW_INITIALIZE VDiskHwInitialize;
HW_PASSIVE_INITIALIZE_ROUTINE VDiskHwPassiveInitialize;
HW_STARTIO VDiskHwStartIo;
VIRTUAL_HW_FIND_ADAPTER VDiskHwFindAdapter;
HW_RESET_BUS VDiskHwResetBus;
HW_ADAPTER_CONTROL VDiskHwAdapterControl;
HW_FREE_ADAPTER_RESOURCES VDiskHwFreeAdapterResources;
HW_PROCESS_SERVICE_REQUEST VDiskHwProcessServiceRequest;
HW_COMPLETE_SERVICE_IRP VDiskHwCompleteServiceIrp;
HW_UNIT_CONTROL VDiskHwUnitControl;
HW_TRACING_ENABLED VDiskHwTracingEnabled;
HW_CLEANUP_TRACING VDiskHwCleanupTracing;

EXTERN_C_END
