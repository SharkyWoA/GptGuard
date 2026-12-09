/*
 * WinShengGptGuard.c - Standalone Disk Class Upper Filter WDM driver for
 * Xiaomi Pad 6S Pro (sheng, Qualcomm SM8550, Windows 11 26H2 ARM64).
 *
 * Stack position:
 *   UpperFilters on {4d36e967-e325-11ce-bfc1-08002be10318} ordered STRICTLY
 *   BEFORE partmgr (e.g. ["WinShengGptGuard", "partmgr"]) so this filter sits
 *   ABOVE disk.sys and BELOW partmgr.sys.
 *
 * Behavior:
 *   1. On IRP_MN_START_DEVICE (after disk.sys starts, at PASSIVE_LEVEL):
 *      - Queries IOCTL_STORAGE_QUERY_PROPERTY (BusType == BusTypeUfs [19]) and
 *        IOCTL_DISK_GET_DRIVE_GEOMETRY (BytesPerSector == 4096).
 *      - Non-UFS or non-4K disks (USB drives, VHDs, etc.) stay in zero-overhead
 *        passthrough mode.
 *      - On UFS 4K disks, reads LBA 0..5 (24 KiB) to populate a 16 KiB NonPagedPoolNx
 *        LBA 2..5 partition-entry cache and performs a boot-time self-heal if on-disk
 *        LBA 1 already has pelba != 2 while LBA 2..5 matches PartitionEntryArrayCRC32.
 *   2. On IRP_MJ_WRITE (any IRQL <= DISPATCH_LEVEL, zero blocking disk I/O):
 *      - Non-UFS disks and writes outside [4096, 24576) immediately skip stack
 *        and forward down.
 *      - Writes overlapping LBA 2..5 ([8192, 24576)) update the in-memory cache.
 *      - Writes covering LBA 1 with EFI PART header and pelba != 2 whose
 *        PartitionEntryArrayCRC32 matches effective LBA 2..5 are rewritten via a
 *        temporary NonPagedPoolNx shadow buffer + shadow MDL (caller's original
 *        buffer is never mutated), restoring pelba = 2 and recomputing HeaderCRC32.
 *      - Fail-open: any mapping/allocation/CRC mismatch forwards the original IRP
 *        unmodified.
 *   3. Control Device Object (\Device\WinShengGptGuard / \\.\WinShengGptGuard):
 *      - Read-only IOCTL_GPTGUARD_GET_STATUS (0x80002400) for lock-safe live
 *        telemetry without any disk/file I/O from the filter driver.
 */
#include <stdint.h>
#include <stddef.h>
#include "WinShengGptCore.h"

/* ---- Freestanding Windows 11 ARM64 WDM ABI types & compile-time offset assertions ---- */
typedef int32_t   NTSTATUS;
typedef uint8_t   BOOLEAN;
typedef uint8_t   UCHAR;
typedef uint8_t   KIRQL;
typedef int8_t    CHAR;
typedef int16_t   CSHORT;
typedef uint16_t  USHORT;
typedef uint16_t  WCHAR;
typedef int32_t   LONG;
typedef uint32_t  ULONG;
typedef int64_t   LONGLONG;
typedef uint64_t  ULONGLONG;
typedef uint64_t  ULONG_PTR;
typedef uint64_t  SIZE_T;
typedef void      VOID;
typedef void     *PVOID;
typedef const WCHAR *PCWSTR;

#define TRUE   ((BOOLEAN)1)
#define FALSE  ((BOOLEAN)0)
#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)

#define PASSIVE_LEVEL                   ((KIRQL)0)

#define STATUS_SUCCESS                  ((NTSTATUS)0x00000000L)
#define STATUS_PENDING                  ((NTSTATUS)0x00000103L)
#define STATUS_MORE_PROCESSING_REQUIRED ((NTSTATUS)0xC0000016L)
#define STATUS_CONTINUE_COMPLETION      STATUS_SUCCESS
#define STATUS_UNSUCCESSFUL             ((NTSTATUS)0xC0000001L)
#define STATUS_INVALID_DEVICE_REQUEST   ((NTSTATUS)0xC0000010L)
#define STATUS_BUFFER_TOO_SMALL         ((NTSTATUS)0xC0000023L)
#define STATUS_INSUFFICIENT_RESOURCES   ((NTSTATUS)0xC000009AL)

#define FILE_DEVICE_DISK                0x00000007UL
#define FILE_DEVICE_UNKNOWN             0x00000022UL
#define FILE_REMOVABLE_MEDIA            0x00000001UL
#define FILE_DEVICE_SECURE_OPEN         0x00000100UL

#define DO_BUFFERED_IO                  0x00000004UL
#define DO_DIRECT_IO                    0x00000010UL
#define DO_DEVICE_INITIALIZING          0x00000080UL
#define DO_POWER_PAGABLE                0x00002000UL

#define IRP_MJ_CREATE                   0x00U
#define IRP_MJ_CLOSE                    0x02U
#define IRP_MJ_READ                     0x03U
#define IRP_MJ_WRITE                    0x04U
#define IRP_MJ_DEVICE_CONTROL           0x0EU
#define IRP_MJ_CLEANUP                  0x12U
#define IRP_MJ_POWER                    0x16U
#define IRP_MJ_PNP                      0x1BU
#define IRP_MJ_MAXIMUM_FUNCTION         0x1BU

#define IRP_MN_START_DEVICE             0x00U
#define IRP_MN_REMOVE_DEVICE            0x02U
#define IRP_MN_DEVICE_USAGE_NOTIFICATION 0x16U
#define IRP_MN_SURPRISE_REMOVAL         0x17U

#define DeviceUsageTypePaging           1UL
#define DeviceUsageTypeHibernation      2UL
#define DeviceUsageTypeDumpFile         3UL

#define SL_PENDING_RETURNED             0x01U
#define SL_INVOKE_ON_CANCEL             0x20U
#define SL_INVOKE_ON_SUCCESS            0x40U
#define SL_INVOKE_ON_ERROR              0x80U

#define IO_NO_INCREMENT                 ((CHAR)0)
#define MDL_MAPPED_TO_SYSTEM_VA         0x0001U
#define MDL_SOURCE_IS_NONPAGED_POOL     0x0004U

#define POOL_FLAG_NON_PAGED             0x0000000000000040ULL
#define NormalPagePriority              16UL
#define MdlMappingNoExecute             0x40000000UL
#define MmCached                        1UL

#define IOCTL_DISK_GET_DRIVE_GEOMETRY   0x00070000UL
#define IOCTL_STORAGE_QUERY_PROPERTY    0x002D1400UL

#define GPTG_POOL_TAG                   0x47545047UL /* 'GPTG' */
#define GPTG_MAGIC_CDO                  0x43444F47UL
#define GPTG_MAGIC_FIDO                 0x4649444FUL
#define GPTG_MAX_SHADOW_BYTES           (16U * 1024U * 1024U)

typedef union _LARGE_INTEGER {
    struct { ULONG LowPart; LONG HighPart; };
    LONGLONG QuadPart;
} LARGE_INTEGER, *PLARGE_INTEGER;

typedef struct _UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    ULONG  _pad0;
    WCHAR *Buffer;
} UNICODE_STRING, *PUNICODE_STRING;
_Static_assert(sizeof(UNICODE_STRING) == 16, "UNICODE_STRING size");

typedef struct __attribute__((aligned(8))) _KEVENT {
    ULONGLONG Opaque[4];
} KEVENT, *PKEVENT;
_Static_assert(sizeof(KEVENT) == 32, "KEVENT size");

typedef struct __attribute__((aligned(8))) _IO_REMOVE_LOCK {
    ULONGLONG Opaque[4];
} IO_REMOVE_LOCK, *PIO_REMOVE_LOCK;
_Static_assert(sizeof(IO_REMOVE_LOCK) == 32, "IO_REMOVE_LOCK size");

typedef struct _IO_STATUS_BLOCK {
    union { NTSTATUS Status; PVOID Pointer; };
    ULONG_PTR Information;
} IO_STATUS_BLOCK, *PIO_STATUS_BLOCK;
_Static_assert(sizeof(IO_STATUS_BLOCK) == 16, "IO_STATUS_BLOCK size");

typedef struct _MDL {
    struct _MDL *Next;
    CSHORT       Size;
    CSHORT       MdlFlags;
    USHORT       AllocationProcessorNumber;
    USHORT       Reserved;
    PVOID        Process;
    PVOID        MappedSystemVa;
    PVOID        StartVa;
    ULONG        ByteCount;
    ULONG        ByteOffset;
} MDL, *PMDL;
_Static_assert(sizeof(MDL) == 0x30, "MDL size");
_Static_assert(offsetof(MDL, MdlFlags) == 0x0A, "MDL.MdlFlags");
_Static_assert(offsetof(MDL, MappedSystemVa) == 0x18, "MDL.MappedSystemVa");
_Static_assert(offsetof(MDL, ByteCount) == 0x28, "MDL.ByteCount");

typedef struct _DRIVER_OBJECT DRIVER_OBJECT, *PDRIVER_OBJECT;
typedef struct _DEVICE_OBJECT DEVICE_OBJECT, *PDEVICE_OBJECT;
typedef struct _IRP IRP, *PIRP;
typedef struct _IO_STACK_LOCATION IO_STACK_LOCATION, *PIO_STACK_LOCATION;

typedef NTSTATUS (*PDRIVER_DISPATCH)(PDEVICE_OBJECT, PIRP);
typedef NTSTATUS (*PDRIVER_ADD_DEVICE)(PDRIVER_OBJECT, PDEVICE_OBJECT);
typedef VOID     (*PDRIVER_UNLOAD)(PDRIVER_OBJECT);
typedef NTSTATUS (*PIO_COMPLETION_ROUTINE)(PDEVICE_OBJECT, PIRP, PVOID);

typedef struct _DRIVER_EXTENSION {
    PDRIVER_OBJECT     DriverObject;
    PDRIVER_ADD_DEVICE AddDevice;
    ULONG              Count;
    ULONG              _pad0;
    UNICODE_STRING     ServiceKeyName;
} DRIVER_EXTENSION, *PDRIVER_EXTENSION;

struct _DRIVER_OBJECT {
    CSHORT            Type;
    CSHORT            Size;
    ULONG             _pad0;
    PDEVICE_OBJECT    DeviceObject;
    ULONG             Flags;
    ULONG             _pad1;
    PVOID             DriverStart;
    ULONG             DriverSize;
    ULONG             _pad2;
    PVOID             DriverSection;
    PDRIVER_EXTENSION DriverExtension;
    UNICODE_STRING    DriverName;
    PUNICODE_STRING   HardwareDatabase;
    PVOID             FastIoDispatch;
    PVOID             DriverInit;
    PVOID             DriverStartIo;
    PDRIVER_UNLOAD    DriverUnload;
    PDRIVER_DISPATCH  MajorFunction[IRP_MJ_MAXIMUM_FUNCTION + 1];
};
_Static_assert(offsetof(DRIVER_OBJECT, DriverExtension) == 0x30, "DO.DriverExtension");
_Static_assert(offsetof(DRIVER_OBJECT, DriverUnload) == 0x68, "DO.DriverUnload");
_Static_assert(offsetof(DRIVER_OBJECT, MajorFunction) == 0x70, "DO.MajorFunction");

struct _DEVICE_OBJECT {
    UCHAR _pad0[0x30];
    ULONG Flags;
    ULONG Characteristics;
    PVOID Vpb;
    PVOID DeviceExtension;
};
_Static_assert(offsetof(DEVICE_OBJECT, Flags) == 0x30, "DEV.Flags");
_Static_assert(offsetof(DEVICE_OBJECT, Characteristics) == 0x34, "DEV.Characteristics");
_Static_assert(offsetof(DEVICE_OBJECT, DeviceExtension) == 0x40, "DEV.DeviceExtension");

struct _IO_STACK_LOCATION {
    UCHAR MajorFunction;
    UCHAR MinorFunction;
    UCHAR Flags;
    UCHAR Control;
    ULONG _pad0;
    union {
        struct {
            ULONG         Length;
            ULONG         _pad_ptr0;
            ULONG         Key;
            ULONG         Flags;
            LARGE_INTEGER ByteOffset;
        } Read;
        struct {
            ULONG         Length;
            ULONG         _pad_ptr0;
            ULONG         Key;
            ULONG         Flags;
            LARGE_INTEGER ByteOffset;
        } Write;
        struct {
            ULONG OutputBufferLength;
            ULONG _p0;
            ULONG InputBufferLength;
            ULONG _p1;
            ULONG IoControlCode;
            ULONG _p2;
            PVOID Type3InputBuffer;
        } DeviceIoControl;
        struct {
            BOOLEAN InPath;
            BOOLEAN Reserved[3];
            ULONG   _pad_ptr0; /* POINTER_ALIGNMENT on 64-bit */
            ULONG   Type;
        } UsageNotification;
        UCHAR Raw[32];
    } Parameters;
    PDEVICE_OBJECT         DeviceObject;
    PVOID                  FileObject;
    PIO_COMPLETION_ROUTINE CompletionRoutine;
    PVOID                  Context;
};
_Static_assert(sizeof(IO_STACK_LOCATION) == 0x48, "IO_STACK_LOCATION size");
_Static_assert(offsetof(IO_STACK_LOCATION, Parameters.Write.Length) == 0x08, "Write.Length");
_Static_assert(offsetof(IO_STACK_LOCATION, Parameters.Write.Key) == 0x10, "Write.Key");
_Static_assert(offsetof(IO_STACK_LOCATION, Parameters.Write.ByteOffset) == 0x18, "Write.ByteOffset");
_Static_assert(offsetof(IO_STACK_LOCATION, Parameters.UsageNotification.InPath) == 0x08, "Usage.InPath");
_Static_assert(offsetof(IO_STACK_LOCATION, Parameters.UsageNotification.Type) == 0x10, "Usage.Type");
_Static_assert(offsetof(IO_STACK_LOCATION, DeviceObject) == 0x28, "SL.DeviceObject");
_Static_assert(offsetof(IO_STACK_LOCATION, FileObject) == 0x30, "SL.FileObject");
_Static_assert(offsetof(IO_STACK_LOCATION, CompletionRoutine) == 0x38, "SL.CompletionRoutine");
_Static_assert(offsetof(IO_STACK_LOCATION, Context) == 0x40, "SL.Context");

struct _IRP {
    CSHORT          Type;
    USHORT          Size;
    ULONG           _pad0;
    PMDL            MdlAddress;
    ULONG           Flags;
    ULONG           _pad1;
    union {
        PVOID SystemBuffer;
    } AssociatedIrp;
    UCHAR           _pad2[0x10];
    IO_STATUS_BLOCK IoStatus;
    CHAR            RequestorMode;
    BOOLEAN         PendingReturned;
    CHAR            StackCount;
    CHAR            CurrentLocation;
    BOOLEAN         Cancel;
    KIRQL           CancelIrql;
    UCHAR           _pad3[0x22];
    PVOID           CancelRoutine;
    PVOID           UserBuffer;
    UCHAR           _pad4[0x40];
    PIO_STACK_LOCATION CurrentStackLocation;
};
_Static_assert(offsetof(IRP, MdlAddress) == 0x08, "IRP.MdlAddress");
_Static_assert(offsetof(IRP, AssociatedIrp.SystemBuffer) == 0x18, "IRP.SystemBuffer");
_Static_assert(offsetof(IRP, IoStatus) == 0x30, "IRP.IoStatus");
_Static_assert(offsetof(IRP, PendingReturned) == 0x41, "IRP.PendingReturned");
_Static_assert(offsetof(IRP, CurrentLocation) == 0x43, "IRP.CurrentLocation");
_Static_assert(offsetof(IRP, CurrentStackLocation) == 0xB8, "IRP.CurrentStackLocation");

typedef struct _STORAGE_PROPERTY_QUERY {
    ULONG PropertyId;
    ULONG QueryType;
    UCHAR AdditionalParameters[1];
} STORAGE_PROPERTY_QUERY;
_Static_assert(sizeof(STORAGE_PROPERTY_QUERY) == 12, "STORAGE_PROPERTY_QUERY size");

typedef struct _STORAGE_DEVICE_DESCRIPTOR {
    ULONG   Version;
    ULONG   Size;
    UCHAR   DeviceType;
    UCHAR   DeviceTypeModifier;
    BOOLEAN RemovableMedia;
    BOOLEAN CommandQueueing;
    ULONG   VendorIdOffset;
    ULONG   ProductIdOffset;
    ULONG   ProductRevisionOffset;
    ULONG   SerialNumberOffset;
    ULONG   BusType;
    ULONG   RawPropertiesLength;
    UCHAR   RawDeviceProperties[1];
} STORAGE_DEVICE_DESCRIPTOR;
_Static_assert(sizeof(STORAGE_DEVICE_DESCRIPTOR) == 40, "STORAGE_DEVICE_DESCRIPTOR size");
_Static_assert(offsetof(STORAGE_DEVICE_DESCRIPTOR, BusType) == 28, "SDD.BusType");

typedef struct _DISK_GEOMETRY {
    LARGE_INTEGER Cylinders;
    ULONG         MediaType;
    ULONG         TracksPerCylinder;
    ULONG         SectorsPerTrack;
    ULONG         BytesPerSector;
} DISK_GEOMETRY;
_Static_assert(sizeof(DISK_GEOMETRY) == 24, "DISK_GEOMETRY size");
_Static_assert(offsetof(DISK_GEOMETRY, BytesPerSector) == 20, "DG.BytesPerSector");

/* ---- Kernel imports (verified against Windows 11 ARM64 WDK binaries) ---- */
__declspec(dllimport) PVOID          ExAllocatePool2(ULONGLONG Flags, SIZE_T NumberOfBytes, ULONG Tag);
__declspec(dllimport) VOID           ExFreePoolWithTag(PVOID P, ULONG Tag);
__declspec(dllimport) NTSTATUS       IoCreateDevice(PDRIVER_OBJECT, ULONG, PUNICODE_STRING, ULONG, ULONG, BOOLEAN, PDEVICE_OBJECT *);
__declspec(dllimport) VOID           IoDeleteDevice(PDEVICE_OBJECT);
__declspec(dllimport) NTSTATUS       IoCreateSymbolicLink(PUNICODE_STRING, PUNICODE_STRING);
__declspec(dllimport) NTSTATUS       IoDeleteSymbolicLink(PUNICODE_STRING);
__declspec(dllimport) PDEVICE_OBJECT IoAttachDeviceToDeviceStack(PDEVICE_OBJECT, PDEVICE_OBJECT);
__declspec(dllimport) VOID           IoDetachDevice(PDEVICE_OBJECT);
__declspec(dllimport) NTSTATUS       IofCallDriver(PDEVICE_OBJECT, PIRP);
__declspec(dllimport) VOID           IofCompleteRequest(PIRP, CHAR);
__declspec(dllimport) NTSTATUS       PoCallDriver(PDEVICE_OBJECT, PIRP);
__declspec(dllimport) VOID           PoStartNextPowerIrp(PIRP);
__declspec(dllimport) VOID           IoInitializeRemoveLockEx(PIO_REMOVE_LOCK, ULONG, ULONG, ULONG, ULONG);
__declspec(dllimport) NTSTATUS       IoAcquireRemoveLockEx(PIO_REMOVE_LOCK, PVOID, const char *, ULONG, ULONG);
__declspec(dllimport) VOID           IoReleaseRemoveLockEx(PIO_REMOVE_LOCK, PVOID, ULONG);
__declspec(dllimport) VOID           IoReleaseRemoveLockAndWaitEx(PIO_REMOVE_LOCK, PVOID, ULONG);
__declspec(dllimport) PIRP           IoBuildDeviceIoControlRequest(ULONG, PDEVICE_OBJECT, PVOID, ULONG, PVOID, ULONG, BOOLEAN, PKEVENT, PIO_STATUS_BLOCK);
__declspec(dllimport) PIRP           IoBuildSynchronousFsdRequest(ULONG, PDEVICE_OBJECT, PVOID, ULONG, PLARGE_INTEGER, PKEVENT, PIO_STATUS_BLOCK);
__declspec(dllimport) PMDL           IoAllocateMdl(PVOID, ULONG, BOOLEAN, BOOLEAN, PIRP);
__declspec(dllimport) VOID           IoFreeMdl(PMDL);
__declspec(dllimport) VOID           MmBuildMdlForNonPagedPool(PMDL);
__declspec(dllimport) PVOID          MmMapLockedPagesSpecifyCache(PMDL, CHAR, ULONG, PVOID, ULONG, ULONG);
__declspec(dllimport) VOID           KeInitializeEvent(PKEVENT, ULONG, BOOLEAN);
__declspec(dllimport) LONG           KeSetEvent(PKEVENT, LONG, BOOLEAN);
__declspec(dllimport) NTSTATUS       KeWaitForSingleObject(PVOID, ULONG, CHAR, BOOLEAN, PLARGE_INTEGER);
__declspec(dllimport) VOID           KeInitializeSpinLock(ULONGLONG *);
__declspec(dllimport) KIRQL          KeAcquireSpinLockRaiseToDpc(ULONGLONG *);
__declspec(dllimport) VOID           KeReleaseSpinLock(ULONGLONG *, KIRQL);
__declspec(dllimport) VOID           RtlInitUnicodeString(PUNICODE_STRING, PCWSTR);
__declspec(dllimport) KIRQL          KeGetCurrentIrql(VOID); /* HAL.dll on ARM64 */

/* ---- Inline WDM helpers ---- */
static inline PIO_STACK_LOCATION IoGetCurrentIrpStackLocation(PIRP Irp) {
    return Irp->CurrentStackLocation;
}

static inline PIO_STACK_LOCATION IoGetNextIrpStackLocation(PIRP Irp) {
    return Irp->CurrentStackLocation - 1;
}

static inline VOID IoSkipCurrentIrpStackLocation(PIRP Irp) {
    Irp->CurrentLocation++;
    Irp->CurrentStackLocation++;
}

static inline VOID IoMarkIrpPending(PIRP Irp) {
    IoGetCurrentIrpStackLocation(Irp)->Control |= SL_PENDING_RETURNED;
}

static inline VOID IoCopyCurrentIrpStackLocationToNext(PIRP Irp) {
    PIO_STACK_LOCATION cur = IoGetCurrentIrpStackLocation(Irp);
    PIO_STACK_LOCATION nxt = IoGetNextIrpStackLocation(Irp);
    nxt->MajorFunction = cur->MajorFunction;
    nxt->MinorFunction = cur->MinorFunction;
    nxt->Flags         = cur->Flags;
    nxt->Control       = 0;
    gpt_mem_copy(nxt->Parameters.Raw, cur->Parameters.Raw, sizeof(cur->Parameters.Raw));
    nxt->FileObject    = cur->FileObject;
}

static inline VOID IoSetCompletionRoutine(
    PIRP Irp, PIO_COMPLETION_ROUTINE Routine, PVOID Ctx,
    BOOLEAN OnSuccess, BOOLEAN OnError, BOOLEAN OnCancel)
{
    PIO_STACK_LOCATION nxt = IoGetNextIrpStackLocation(Irp);
    nxt->CompletionRoutine = Routine;
    nxt->Context           = Ctx;
    nxt->Control           = 0;
    if (OnSuccess) nxt->Control |= SL_INVOKE_ON_SUCCESS;
    if (OnError)   nxt->Control |= SL_INVOKE_ON_ERROR;
    if (OnCancel)  nxt->Control |= SL_INVOKE_ON_CANCEL;
}

static inline PVOID MmGetSystemAddressForMdlSafe(PMDL Mdl, ULONG Priority) {
    if (!Mdl) return NULL;
    if ((Mdl->MdlFlags & (MDL_MAPPED_TO_SYSTEM_VA | MDL_SOURCE_IS_NONPAGED_POOL)) != 0) {
        return Mdl->MappedSystemVa;
    }
    return MmMapLockedPagesSpecifyCache(Mdl, 0 /*KernelMode*/, MmCached, NULL, FALSE, Priority);
}

static void zero_mem(void *p, size_t n) {
    uint8_t *b = (uint8_t *)p;
    for (size_t i = 0; i < n; i++) b[i] = 0;
}

/* ---- Device Extensions & Global Telemetry ---- */
typedef struct _GPT_COMMON_EXT {
    uint32_t magic;
} GPT_COMMON_EXT;

typedef struct _GPT_CDO_EXT {
    uint32_t magic; /* GPTG_MAGIC_CDO */
} GPT_CDO_EXT;

typedef struct _GPT_FIDO_EXT {
    uint32_t        magic;          /* GPTG_MAGIC_FIDO */
    uint32_t        slot_idx;       /* 0..GPTGUARD_MAX_DISKS-1 or UINT32_MAX */
    PDEVICE_OBJECT  self;
    PDEVICE_OBJECT  pdo;
    PDEVICE_OBJECT  lower_dev;
    IO_REMOVE_LOCK  rem_lock;
    KEVENT          usage_lock;     /* SynchronizationEvent, PASSIVE_LEVEL */
    ULONGLONG       cache_lock;     /* KSPIN_LOCK for cache + counters */
    uint32_t        is_ufs_4k;      /* atomic: 1 iff BusTypeUfs && BPS==4096 */
    uint32_t        bus_type;
    uint32_t        bytes_per_sector;
    uint32_t        paging_count;
    uint32_t        hiber_count;
    uint32_t        dump_count;
    GPT_GUARD_CACHE cache;          /* 16 KiB NonPagedPoolNx LBA 2..5 cache */
} GPT_FIDO_EXT;

typedef struct _GPT_WRITE_CTX {
    GPT_FIDO_EXT *ext;
    PMDL          orig_mdl;
    PMDL          shadow_mdl;
    PVOID         orig_sysbuf;
    uint8_t      *shadow_buf;
    uint64_t      old_pelba;
    uint32_t      new_hcrc;
    BOOLEAN       use_mdl;
} GPT_WRITE_CTX;

static PDEVICE_OBJECT     g_Cdo = NULL;
static UNICODE_STRING     g_CdoName;
static UNICODE_STRING     g_CdoSymLink;
static BOOLEAN            g_CdoSymCreated = FALSE;

static ULONGLONG          g_StatLock = 0ULL;
static GPTGUARD_DISK_STAT g_DiskStats[GPTGUARD_MAX_DISKS];
static uint32_t           g_TotalBootHeals = 0U;
static uint32_t           g_TotalIntercepts = 0U;
static uint32_t           g_TotalLba1Writes = 0U;
static uint32_t           g_TotalFailOpen = 0U;

static uint32_t alloc_stat_slot(uint32_t dev_flags) {
    KIRQL old_irql = KeAcquireSpinLockRaiseToDpc(&g_StatLock);
    uint32_t chosen = 0xFFFFFFFFU;
    for (uint32_t i = 0; i < GPTGUARD_MAX_DISKS; i++) {
        if (!g_DiskStats[i].active) {
            zero_mem(&g_DiskStats[i], sizeof(g_DiskStats[i]));
            g_DiskStats[i].active = 1U;
            g_DiskStats[i].device_flags = dev_flags;
            chosen = i;
            break;
        }
    }
    KeReleaseSpinLock(&g_StatLock, old_irql);
    return chosen;
}

static void free_stat_slot(uint32_t slot) {
    if (slot >= GPTGUARD_MAX_DISKS) return;
    KIRQL old_irql = KeAcquireSpinLockRaiseToDpc(&g_StatLock);
    g_DiskStats[slot].active = 0U;
    KeReleaseSpinLock(&g_StatLock, old_irql);
}

/* ---- Synchronous IRP helpers (PASSIVE_LEVEL only) ---- */
static NTSTATUS GptSyncCompletion(PDEVICE_OBJECT Dev, PIRP Irp, PVOID Ctx) {
    (void)Dev;
    (void)Irp;
    KeSetEvent((PKEVENT)Ctx, 0, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS GptForwardIrpSync(PDEVICE_OBJECT Lower, PIRP Irp) {
    KEVENT ev;
    KeInitializeEvent(&ev, 0 /*NotificationEvent*/, FALSE);
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, GptSyncCompletion, &ev, TRUE, TRUE, TRUE);
    NTSTATUS st = IofCallDriver(Lower, Irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ev, 0 /*Executive*/, 0 /*KernelMode*/, FALSE, NULL);
        st = Irp->IoStatus.Status;
    }
    return st;
}

static NTSTATUS GptSendIoctlSync(
    PDEVICE_OBJECT Lower, ULONG Ioctl,
    PVOID InBuf, ULONG InLen, PVOID OutBuf, ULONG OutLen)
{
    KEVENT ev;
    IO_STATUS_BLOCK iosb;
    zero_mem(&iosb, sizeof(iosb));
    KeInitializeEvent(&ev, 0 /*NotificationEvent*/, FALSE);
    PIRP irp = IoBuildDeviceIoControlRequest(
        Ioctl, Lower, InBuf, InLen, OutBuf, OutLen, FALSE, &ev, &iosb);
    if (!irp) return STATUS_INSUFFICIENT_RESOURCES;
    NTSTATUS st = IofCallDriver(Lower, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ev, 0, 0, FALSE, NULL);
        st = iosb.Status;
    }
    return st;
}

static NTSTATUS GptSendFsdSync(
    PDEVICE_OBJECT Lower, ULONG MajorFunc,
    PVOID Buf, ULONG Len, uint64_t ByteOffset)
{
    KEVENT ev;
    IO_STATUS_BLOCK iosb;
    LARGE_INTEGER off;
    zero_mem(&iosb, sizeof(iosb));
    off.QuadPart = (LONGLONG)ByteOffset;
    KeInitializeEvent(&ev, 0 /*NotificationEvent*/, FALSE);
    PIRP irp = IoBuildSynchronousFsdRequest(MajorFunc, Lower, Buf, Len, &off, &ev, &iosb);
    if (!irp) return STATUS_INSUFFICIENT_RESOURCES;
    NTSTATUS st = IofCallDriver(Lower, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ev, 0, 0, FALSE, NULL);
        st = iosb.Status;
    }
    if (NT_SUCCESS(st) && iosb.Information < (ULONG_PTR)Len) {
        return STATUS_UNSUCCESSFUL;
    }
    return st;
}

/*
 * Probe lower disk at PASSIVE_LEVEL after IRP_MN_START_DEVICE completes:
 *   1. Check BusType == BusTypeUfs (19) and BytesPerSector == 4096.
 *   2. If matched, read LBA 0..5 (24 KiB) to initialize LBA 2..5 cache and
 *      perform boot-time self-heal if on-disk LBA 1 is already damaged.
 * Fail-open: any probe/read error leaves the disk in safe passthrough mode.
 */
static void GptProbeAndInitUfsDisk(GPT_FIDO_EXT *ext) {
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return;

    typedef struct _PROBE_BUF {
        STORAGE_PROPERTY_QUERY query;
        DISK_GEOMETRY          geom;
        uint8_t                desc_raw[512];
    } PROBE_BUF;

    PROBE_BUF *pb = (PROBE_BUF *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(PROBE_BUF), GPTG_POOL_TAG);
    if (!pb) return;
    zero_mem(pb, sizeof(*pb));

    uint32_t bus_type = 0U;
    uint32_t bps = 0U;

    pb->query.PropertyId = 0U; /* StorageDeviceProperty */
    pb->query.QueryType  = 0U; /* PropertyStandardQuery */
    if (NT_SUCCESS(GptSendIoctlSync(
            ext->lower_dev, IOCTL_STORAGE_QUERY_PROPERTY,
            &pb->query, sizeof(pb->query), pb->desc_raw, sizeof(pb->desc_raw)))) {
        const STORAGE_DEVICE_DESCRIPTOR *sdd = (const STORAGE_DEVICE_DESCRIPTOR *)pb->desc_raw;
        if (sdd->Size >= sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
            bus_type = sdd->BusType;
        }
    }

    if (NT_SUCCESS(GptSendIoctlSync(
            ext->lower_dev, IOCTL_DISK_GET_DRIVE_GEOMETRY,
            NULL, 0U, &pb->geom, sizeof(pb->geom)))) {
        bps = pb->geom.BytesPerSector;
    }

    ExFreePoolWithTag(pb, GPTG_POOL_TAG);

    ext->bus_type = bus_type;
    ext->bytes_per_sector = bps;

    uint32_t is_target = (bus_type == GPTG_BUS_TYPE_UFS && bps == GPTG_SECTOR_SIZE) ? 1U : 0U;
    uint32_t boot_healed = 0U;
    uint64_t boot_old_pelba = 0ULL;
    uint32_t boot_new_hcrc = 0U;
    uint32_t cache_valid = 0U;

    if (is_target) {
        /* Allocate page-aligned 24 KiB buffer in NonPagedPoolNx (never on stack!). */
        uint8_t *lba_buf = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, GPTG_BOOT_READ_BYTES, GPTG_POOL_TAG);
        if (lba_buf) {
            if (NT_SUCCESS(GptSendFsdSync(ext->lower_dev, IRP_MJ_READ, lba_buf, GPTG_BOOT_READ_BYTES, 0ULL))) {
                KIRQL old_irql = KeAcquireSpinLockRaiseToDpc(&ext->cache_lock);
                int need_heal = gpt_guard_init_and_check_boot(
                    lba_buf, &ext->cache, &boot_old_pelba, &boot_new_hcrc);
                cache_valid = ext->cache.valid;
                KeReleaseSpinLock(&ext->cache_lock, old_irql);

                if (need_heal) {
                    /* Write patched LBA 1 (4 KiB at offset 4096) directly to disk.sys */
                    if (NT_SUCCESS(GptSendFsdSync(
                            ext->lower_dev, IRP_MJ_WRITE,
                            lba_buf + GPTG_LBA1_OFFSET, GPTG_SECTOR_SIZE, GPTG_LBA1_OFFSET))) {
                        boot_healed = 1U;
                        __atomic_fetch_add(&g_TotalBootHeals, 1U, __ATOMIC_RELAXED);
                    }
                }
            }
            ExFreePoolWithTag(lba_buf, GPTG_POOL_TAG);
        }
        /* Publish target mode after cache initialization */
        __atomic_store_n(&ext->is_ufs_4k, 1U, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&ext->is_ufs_4k, 0U, __ATOMIC_RELEASE);
    }

    if (ext->slot_idx < GPTGUARD_MAX_DISKS) {
        KIRQL old_irql = KeAcquireSpinLockRaiseToDpc(&g_StatLock);
        GPTGUARD_DISK_STAT *st = &g_DiskStats[ext->slot_idx];
        st->bus_type = bus_type;
        st->bytes_per_sector = bps;
        st->is_ufs_4k = is_target;
        st->cache_valid = cache_valid;
        st->device_flags = ext->self->Flags;
        if (boot_healed) {
            st->boot_healed = 1U;
            st->boot_old_pelba = boot_old_pelba;
            st->last_new_hcrc = boot_new_hcrc;
        }
        KeReleaseSpinLock(&g_StatLock, old_irql);
    }
}

/* ---- Control Device Object (CDO) Dispatch ---- */
static NTSTATUS GptGuardCdoDispatch(PDEVICE_OBJECT Dev, PIRP Irp) {
    (void)Dev;
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS st = STATUS_SUCCESS;
    ULONG_PTR info = 0;

    if (sl->MajorFunction == IRP_MJ_CREATE ||
        sl->MajorFunction == IRP_MJ_CLOSE  ||
        sl->MajorFunction == IRP_MJ_CLEANUP) {
        st = STATUS_SUCCESS;
    } else if (sl->MajorFunction == IRP_MJ_DEVICE_CONTROL) {
        ULONG code    = sl->Parameters.DeviceIoControl.IoControlCode;
        ULONG out_len = sl->Parameters.DeviceIoControl.OutputBufferLength;
        if (code == IOCTL_GPTGUARD_GET_STATUS) {
            if (out_len < sizeof(GPTGUARD_STATUS_OUT) || !Irp->AssociatedIrp.SystemBuffer) {
                st = STATUS_BUFFER_TOO_SMALL;
            } else {
                GPTGUARD_STATUS_OUT *o = (GPTGUARD_STATUS_OUT *)Irp->AssociatedIrp.SystemBuffer;
                zero_mem(o, sizeof(*o));
                o->version          = GPTGUARD_STATUS_VERSION;
                o->boot_heals       = __atomic_load_n(&g_TotalBootHeals, __ATOMIC_RELAXED);
                o->total_intercepts = __atomic_load_n(&g_TotalIntercepts, __ATOMIC_RELAXED);
                o->lba1_writes_seen = __atomic_load_n(&g_TotalLba1Writes, __ATOMIC_RELAXED);
                o->fail_open_events = __atomic_load_n(&g_TotalFailOpen, __ATOMIC_RELAXED);

                KIRQL old_irql = KeAcquireSpinLockRaiseToDpc(&g_StatLock);
                for (uint32_t i = 0; i < GPTGUARD_MAX_DISKS; i++) {
                    o->disks[i] = g_DiskStats[i];
                    if (g_DiskStats[i].active) {
                        o->attached_disks++;
                        if (g_DiskStats[i].is_ufs_4k) o->ufs_4k_disks++;
                        else o->passthrough_disks++;
                    }
                }
                KeReleaseSpinLock(&g_StatLock, old_irql);
                info = sizeof(GPTGUARD_STATUS_OUT);
                st = STATUS_SUCCESS;
            }
        } else {
            st = STATUS_INVALID_DEVICE_REQUEST;
        }
    } else {
        st = STATUS_INVALID_DEVICE_REQUEST;
    }

    Irp->IoStatus.Status = st;
    Irp->IoStatus.Information = info;
    IofCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}

/* ---- IRP_MJ_WRITE Intercept & Shadow-Buffer Completion ---- */
static NTSTATUS GptGuardWriteCompletion(PDEVICE_OBJECT Dev, PIRP Irp, PVOID Context) {
    (void)Dev;
    if (Irp->PendingReturned) {
        IoMarkIrpPending(Irp);
    }

    GPT_WRITE_CTX *ctx = (GPT_WRITE_CTX *)Context;
    GPT_FIDO_EXT *ext = ctx->ext;

    /* Restore caller's original buffer descriptor before upper drivers inspect the IRP */
    if (ctx->use_mdl) {
        Irp->MdlAddress = ctx->orig_mdl;
    } else {
        Irp->AssociatedIrp.SystemBuffer = ctx->orig_sysbuf;
    }

    if (ctx->shadow_mdl) IoFreeMdl(ctx->shadow_mdl);
    if (ctx->shadow_buf) ExFreePoolWithTag(ctx->shadow_buf, GPTG_POOL_TAG);

    uint64_t old_pelba = ctx->old_pelba;
    uint32_t new_hcrc  = ctx->new_hcrc;
    ExFreePoolWithTag(ctx, GPTG_POOL_TAG);

    __atomic_fetch_add(&g_TotalIntercepts, 1U, __ATOMIC_RELAXED);
    if (ext->slot_idx < GPTGUARD_MAX_DISKS) {
        KIRQL old_irql = KeAcquireSpinLockRaiseToDpc(&g_StatLock);
        g_DiskStats[ext->slot_idx].intercept_count++;
        g_DiskStats[ext->slot_idx].last_old_pelba = old_pelba;
        g_DiskStats[ext->slot_idx].last_new_hcrc  = new_hcrc;
        KeReleaseSpinLock(&g_StatLock, old_irql);
    }

    IoReleaseRemoveLockEx(&ext->rem_lock, Irp, sizeof(IO_REMOVE_LOCK));
    return STATUS_CONTINUE_COMPLETION;
}

static NTSTATUS GptGuardWrite(PDEVICE_OBJECT Dev, PIRP Irp) {
    GPT_COMMON_EXT *cext = (GPT_COMMON_EXT *)Dev->DeviceExtension;
    if (cext->magic == GPTG_MAGIC_CDO) {
        return GptGuardCdoDispatch(Dev, Irp);
    }

    GPT_FIDO_EXT *ext = (GPT_FIDO_EXT *)Dev->DeviceExtension;
    NTSTATUS rlst = IoAcquireRemoveLockEx(&ext->rem_lock, Irp, "", 0, sizeof(IO_REMOVE_LOCK));
    if (!NT_SUCCESS(rlst)) {
        Irp->IoStatus.Status = rlst;
        Irp->IoStatus.Information = 0;
        IofCompleteRequest(Irp, IO_NO_INCREMENT);
        return rlst;
    }

    /* Fast path 1: non-UFS / non-4K disks */
    if (!__atomic_load_n(&ext->is_ufs_4k, __ATOMIC_ACQUIRE)) {
        IoSkipCurrentIrpStackLocation(Irp);
        NTSTATUS st = IofCallDriver(ext->lower_dev, Irp);
        IoReleaseRemoveLockEx(&ext->rem_lock, Irp, sizeof(IO_REMOVE_LOCK));
        return st;
    }

    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    ULONG len = sl->Parameters.Write.Length;
    LONGLONG signed_off = sl->Parameters.Write.ByteOffset.QuadPart;

    /* Fast path 2: writes outside [4096, 24576) (LBA 1..5) */
    if (len == 0U || signed_off < 0 ||
        !gpt_guard_range_overlaps((uint64_t)signed_off, len, GPTG_LBA1_OFFSET, GPTG_LBA5_END)) {
        IoSkipCurrentIrpStackLocation(Irp);
        NTSTATUS st = IofCallDriver(ext->lower_dev, Irp);
        IoReleaseRemoveLockEx(&ext->rem_lock, Irp, sizeof(IO_REMOVE_LOCK));
        return st;
    }

    uint64_t byte_off = (uint64_t)signed_off;
    const uint8_t *buf = NULL;
    BOOLEAN use_mdl = FALSE;

    if (Irp->MdlAddress) {
        /* Fail-open on chained MDLs or short MDLs */
        if (Irp->MdlAddress->Next == NULL && Irp->MdlAddress->ByteCount >= len) {
            buf = (const uint8_t *)MmGetSystemAddressForMdlSafe(
                Irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);
            use_mdl = TRUE;
        }
    } else if (Irp->AssociatedIrp.SystemBuffer) {
        buf = (const uint8_t *)Irp->AssociatedIrp.SystemBuffer;
        use_mdl = FALSE;
    }

    if (!buf) {
        __atomic_fetch_add(&g_TotalFailOpen, 1U, __ATOMIC_RELAXED);
        IoSkipCurrentIrpStackLocation(Irp);
        NTSTATUS st = IofCallDriver(ext->lower_dev, Irp);
        IoReleaseRemoveLockEx(&ext->rem_lock, Irp, sizeof(IO_REMOVE_LOCK));
        return st;
    }

    int touches_lba1  = gpt_guard_range_overlaps(byte_off, len, GPTG_LBA1_OFFSET, GPTG_LBA1_END);
    int touches_lba25 = gpt_guard_range_overlaps(byte_off, len, GPTG_LBA2_OFFSET, GPTG_LBA5_END);

    if (touches_lba1) {
        __atomic_fetch_add(&g_TotalLba1Writes, 1U, __ATOMIC_RELAXED);
        if (ext->slot_idx < GPTGUARD_MAX_DISKS) {
            KIRQL sirql = KeAcquireSpinLockRaiseToDpc(&g_StatLock);
            g_DiskStats[ext->slot_idx].lba1_writes_seen++;
            KeReleaseSpinLock(&g_StatLock, sirql);
        }
    }

    /* O(1) fast pre-check before touching spinlock or computing CRC32 */
    uint32_t arr_bytes = 0U, pecrc = 0U;
    uint64_t old_pelba = 0ULL;
    int suspect = touches_lba1 && gpt_guard_write_has_suspect_lba1(
        byte_off, buf, len, &arr_bytes, &pecrc, &old_pelba);

    int should_patch = 0;
    if (suspect || touches_lba25) {
        KIRQL old_irql = KeAcquireSpinLockRaiseToDpc(&ext->cache_lock);
        if (suspect) {
            should_patch = gpt_guard_verify_crc_for_write(
                &ext->cache, byte_off, buf, len, arr_bytes, pecrc);
        }
        int cache_updated = 0;
        if (touches_lba25) {
            cache_updated = gpt_guard_update_cache_from_write(&ext->cache, byte_off, buf, len);
        }
        uint32_t cvalid = ext->cache.valid;
        KeReleaseSpinLock(&ext->cache_lock, old_irql);

        if (cache_updated && ext->slot_idx < GPTGUARD_MAX_DISKS) {
            KIRQL sirql = KeAcquireSpinLockRaiseToDpc(&g_StatLock);
            g_DiskStats[ext->slot_idx].lba2_5_updates++;
            g_DiskStats[ext->slot_idx].cache_valid = cvalid;
            KeReleaseSpinLock(&g_StatLock, sirql);
        }
    }

    if (should_patch && len <= GPTG_MAX_SHADOW_BYTES) {
        GPT_WRITE_CTX *ctx = (GPT_WRITE_CTX *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(GPT_WRITE_CTX), GPTG_POOL_TAG);
        uint8_t *shadow_buf = ctx ? (uint8_t *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, (SIZE_T)len, GPTG_POOL_TAG) : NULL;
        PMDL shadow_mdl = NULL;
        if (ctx && shadow_buf && use_mdl) {
            shadow_mdl = IoAllocateMdl(shadow_buf, len, FALSE, FALSE, NULL);
            if (shadow_mdl) {
                MmBuildMdlForNonPagedPool(shadow_mdl);
            }
        }

        if (ctx && shadow_buf && (!use_mdl || shadow_mdl)) {
            gpt_mem_copy(shadow_buf, buf, (size_t)len);
            uint32_t new_hcrc = 0U;
            if (gpt_guard_apply_patch_to_shadow(shadow_buf, byte_off, len, &new_hcrc)) {
                ctx->ext         = ext;
                ctx->orig_mdl    = Irp->MdlAddress;
                ctx->shadow_mdl  = shadow_mdl;
                ctx->orig_sysbuf = Irp->AssociatedIrp.SystemBuffer;
                ctx->shadow_buf  = shadow_buf;
                ctx->old_pelba   = old_pelba;
                ctx->new_hcrc    = new_hcrc;
                ctx->use_mdl     = use_mdl;

                if (use_mdl) {
                    Irp->MdlAddress = shadow_mdl;
                } else {
                    Irp->AssociatedIrp.SystemBuffer = shadow_buf;
                }

                IoCopyCurrentIrpStackLocationToNext(Irp);
                IoSetCompletionRoutine(Irp, GptGuardWriteCompletion, ctx, TRUE, TRUE, TRUE);
                /* Remove lock is released inside GptGuardWriteCompletion */
                return IofCallDriver(ext->lower_dev, Irp);
            }
        }

        /* Allocation or patch setup failed: fail-open cleanly */
        if (shadow_mdl) IoFreeMdl(shadow_mdl);
        if (shadow_buf) ExFreePoolWithTag(shadow_buf, GPTG_POOL_TAG);
        if (ctx)        ExFreePoolWithTag(ctx, GPTG_POOL_TAG);
        __atomic_fetch_add(&g_TotalFailOpen, 1U, __ATOMIC_RELAXED);
    }

    IoSkipCurrentIrpStackLocation(Irp);
    NTSTATUS st = IofCallDriver(ext->lower_dev, Irp);
    IoReleaseRemoveLockEx(&ext->rem_lock, Irp, sizeof(IO_REMOVE_LOCK));
    return st;
}

/* ---- PnP, Power, Default Passthrough, AddDevice, DriverEntry ---- */
static NTSTATUS GptGuardPnp(PDEVICE_OBJECT Dev, PIRP Irp) {
    GPT_COMMON_EXT *cext = (GPT_COMMON_EXT *)Dev->DeviceExtension;
    if (cext->magic == GPTG_MAGIC_CDO) {
        return GptGuardCdoDispatch(Dev, Irp);
    }

    GPT_FIDO_EXT *ext = (GPT_FIDO_EXT *)Dev->DeviceExtension;
    NTSTATUS rlst = IoAcquireRemoveLockEx(&ext->rem_lock, Irp, "", 0, sizeof(IO_REMOVE_LOCK));
    if (!NT_SUCCESS(rlst)) {
        Irp->IoStatus.Status = rlst;
        Irp->IoStatus.Information = 0;
        IofCompleteRequest(Irp, IO_NO_INCREMENT);
        return rlst;
    }

    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    UCHAR minor = sl->MinorFunction;

    if (minor == IRP_MN_START_DEVICE) {
        NTSTATUS st = GptForwardIrpSync(ext->lower_dev, Irp);
        if (NT_SUCCESS(st)) {
            GptProbeAndInitUfsDisk(ext);
        }
        Irp->IoStatus.Status = st;
        IofCompleteRequest(Irp, IO_NO_INCREMENT);
        IoReleaseRemoveLockEx(&ext->rem_lock, Irp, sizeof(IO_REMOVE_LOCK));
        return st;
    }

    if (minor == IRP_MN_DEVICE_USAGE_NOTIFICATION) {
        BOOLEAN in_path = sl->Parameters.UsageNotification.InPath;
        ULONG utype = sl->Parameters.UsageNotification.Type;
        BOOLEAN cleared_pagable = FALSE;

        KeWaitForSingleObject(&ext->usage_lock, 0, 0, FALSE, NULL);
        if (in_path && (Dev->Flags & DO_POWER_PAGABLE)) {
            Dev->Flags &= ~DO_POWER_PAGABLE;
            cleared_pagable = TRUE;
        }

        NTSTATUS st = GptForwardIrpSync(ext->lower_dev, Irp);
        if (NT_SUCCESS(st)) {
            uint32_t *cnt = NULL;
            if (utype == DeviceUsageTypePaging)      cnt = &ext->paging_count;
            else if (utype == DeviceUsageTypeHibernation) cnt = &ext->hiber_count;
            else if (utype == DeviceUsageTypeDumpFile)    cnt = &ext->dump_count;
            if (cnt) {
                if (in_path) (*cnt)++;
                else if (*cnt > 0U) (*cnt)--;
            }

            if (!in_path) {
                if (ext->paging_count == 0U && ext->hiber_count == 0U && ext->dump_count == 0U &&
                    (ext->lower_dev->Flags & DO_POWER_PAGABLE)) {
                    Dev->Flags |= DO_POWER_PAGABLE;
                }
            } else {
                if ((ext->lower_dev->Flags & DO_POWER_PAGABLE) == 0U) {
                    Dev->Flags &= ~DO_POWER_PAGABLE;
                }
            }

            if (ext->slot_idx < GPTGUARD_MAX_DISKS) {
                KIRQL sirql = KeAcquireSpinLockRaiseToDpc(&g_StatLock);
                g_DiskStats[ext->slot_idx].usage_paging = ext->paging_count;
                g_DiskStats[ext->slot_idx].usage_hiber  = ext->hiber_count;
                g_DiskStats[ext->slot_idx].usage_dump   = ext->dump_count;
                g_DiskStats[ext->slot_idx].device_flags = Dev->Flags;
                KeReleaseSpinLock(&g_StatLock, sirql);
            }
        } else if (cleared_pagable) {
            Dev->Flags |= DO_POWER_PAGABLE;
        }
        KeSetEvent(&ext->usage_lock, 0, FALSE);

        Irp->IoStatus.Status = st;
        IofCompleteRequest(Irp, IO_NO_INCREMENT);
        IoReleaseRemoveLockEx(&ext->rem_lock, Irp, sizeof(IO_REMOVE_LOCK));
        return st;
    }

    if (minor == IRP_MN_SURPRISE_REMOVAL) {
        __atomic_store_n(&ext->is_ufs_4k, 0U, __ATOMIC_RELEASE);
        IoSkipCurrentIrpStackLocation(Irp);
        NTSTATUS st = IofCallDriver(ext->lower_dev, Irp);
        IoReleaseRemoveLockEx(&ext->rem_lock, Irp, sizeof(IO_REMOVE_LOCK));
        return st;
    }

    if (minor == IRP_MN_REMOVE_DEVICE) {
        __atomic_store_n(&ext->is_ufs_4k, 0U, __ATOMIC_RELEASE);
        /* Waits for all in-flight I/Os (including shadow-buffer completions) to finish */
        IoReleaseRemoveLockAndWaitEx(&ext->rem_lock, Irp, sizeof(IO_REMOVE_LOCK));
        PDEVICE_OBJECT lower = ext->lower_dev;
        free_stat_slot(ext->slot_idx);
        IoSkipCurrentIrpStackLocation(Irp);
        NTSTATUS st = IofCallDriver(lower, Irp);
        IoDetachDevice(lower);
        IoDeleteDevice(Dev);
        return st;
    }

    IoSkipCurrentIrpStackLocation(Irp);
    NTSTATUS st = IofCallDriver(ext->lower_dev, Irp);
    IoReleaseRemoveLockEx(&ext->rem_lock, Irp, sizeof(IO_REMOVE_LOCK));
    return st;
}

static NTSTATUS GptGuardPower(PDEVICE_OBJECT Dev, PIRP Irp) {
    GPT_COMMON_EXT *cext = (GPT_COMMON_EXT *)Dev->DeviceExtension;
    if (cext->magic == GPTG_MAGIC_CDO) {
        PoStartNextPowerIrp(Irp);
        return GptGuardCdoDispatch(Dev, Irp);
    }

    GPT_FIDO_EXT *ext = (GPT_FIDO_EXT *)Dev->DeviceExtension;
    NTSTATUS rlst = IoAcquireRemoveLockEx(&ext->rem_lock, Irp, "", 0, sizeof(IO_REMOVE_LOCK));
    if (!NT_SUCCESS(rlst)) {
        PoStartNextPowerIrp(Irp);
        Irp->IoStatus.Status = rlst;
        Irp->IoStatus.Information = 0;
        IofCompleteRequest(Irp, IO_NO_INCREMENT);
        return rlst;
    }

    PoStartNextPowerIrp(Irp);
    IoSkipCurrentIrpStackLocation(Irp);
    NTSTATUS st = PoCallDriver(ext->lower_dev, Irp);
    IoReleaseRemoveLockEx(&ext->rem_lock, Irp, sizeof(IO_REMOVE_LOCK));
    return st;
}

static NTSTATUS GptGuardPassThrough(PDEVICE_OBJECT Dev, PIRP Irp) {
    GPT_COMMON_EXT *cext = (GPT_COMMON_EXT *)Dev->DeviceExtension;
    if (cext->magic == GPTG_MAGIC_CDO) {
        return GptGuardCdoDispatch(Dev, Irp);
    }

    GPT_FIDO_EXT *ext = (GPT_FIDO_EXT *)Dev->DeviceExtension;
    NTSTATUS rlst = IoAcquireRemoveLockEx(&ext->rem_lock, Irp, "", 0, sizeof(IO_REMOVE_LOCK));
    if (!NT_SUCCESS(rlst)) {
        Irp->IoStatus.Status = rlst;
        Irp->IoStatus.Information = 0;
        IofCompleteRequest(Irp, IO_NO_INCREMENT);
        return rlst;
    }

    IoSkipCurrentIrpStackLocation(Irp);
    NTSTATUS st = IofCallDriver(ext->lower_dev, Irp);
    IoReleaseRemoveLockEx(&ext->rem_lock, Irp, sizeof(IO_REMOVE_LOCK));
    return st;
}

static NTSTATUS GptGuardAddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT PhysicalDeviceObject) {
    PDEVICE_OBJECT fido = NULL;
    NTSTATUS st = IoCreateDevice(
        DriverObject, sizeof(GPT_FIDO_EXT), NULL,
        FILE_DEVICE_DISK, FILE_DEVICE_SECURE_OPEN, FALSE, &fido);
    if (!NT_SUCCESS(st)) return st;

    GPT_FIDO_EXT *ext = (GPT_FIDO_EXT *)fido->DeviceExtension;
    zero_mem(ext, sizeof(*ext));
    ext->magic = GPTG_MAGIC_FIDO;
    ext->self  = fido;
    ext->pdo   = PhysicalDeviceObject;

    PDEVICE_OBJECT lower = IoAttachDeviceToDeviceStack(fido, PhysicalDeviceObject);
    if (!lower) {
        IoDeleteDevice(fido);
        return STATUS_UNSUCCESSFUL;
    }
    ext->lower_dev = lower;

    /* Inherit buffering and power-pageable flags & removable characteristic from lower disk device */
    fido->Flags |= (lower->Flags & (DO_DIRECT_IO | DO_BUFFERED_IO | DO_POWER_PAGABLE));
    fido->Characteristics |= (lower->Characteristics & FILE_REMOVABLE_MEDIA);

    IoInitializeRemoveLockEx(&ext->rem_lock, GPTG_POOL_TAG, 0, 0, sizeof(IO_REMOVE_LOCK));
    KeInitializeSpinLock(&ext->cache_lock);
    KeInitializeEvent(&ext->usage_lock, 1 /*SynchronizationEvent*/, TRUE);
    ext->slot_idx = alloc_stat_slot(fido->Flags);

    fido->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static VOID GptGuardUnload(PDRIVER_OBJECT DriverObject) {
    (void)DriverObject;
    if (g_CdoSymCreated) {
        IoDeleteSymbolicLink(&g_CdoSymLink);
        g_CdoSymCreated = FALSE;
    }
    if (g_Cdo) {
        IoDeleteDevice(g_Cdo);
        g_Cdo = NULL;
    }
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    (void)RegistryPath;
    KeInitializeSpinLock(&g_StatLock);
    zero_mem(g_DiskStats, sizeof(g_DiskStats));

    DriverObject->DriverUnload = GptGuardUnload;
    DriverObject->DriverExtension->AddDevice = GptGuardAddDevice;

    for (ULONG i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) {
        DriverObject->MajorFunction[i] = GptGuardPassThrough;
    }
    DriverObject->MajorFunction[IRP_MJ_WRITE] = GptGuardWrite;
    DriverObject->MajorFunction[IRP_MJ_PNP]   = GptGuardPnp;
    DriverObject->MajorFunction[IRP_MJ_POWER] = GptGuardPower;

    /* Create optional read-only Control Device Object for diagnostics; never fail DriverEntry if unavailable */
    RtlInitUnicodeString(&g_CdoName, L"\\Device\\WinShengGptGuard");
    RtlInitUnicodeString(&g_CdoSymLink, L"\\DosDevices\\WinShengGptGuard");
    PDEVICE_OBJECT cdo = NULL;
    if (NT_SUCCESS(IoCreateDevice(
            DriverObject, sizeof(GPT_CDO_EXT), &g_CdoName,
            FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &cdo))) {
        GPT_CDO_EXT *cext = (GPT_CDO_EXT *)cdo->DeviceExtension;
        cext->magic = GPTG_MAGIC_CDO;
        cdo->Flags |= DO_BUFFERED_IO;
        if (NT_SUCCESS(IoCreateSymbolicLink(&g_CdoSymLink, &g_CdoName))) {
            g_CdoSymCreated = TRUE;
        }
        g_Cdo = cdo;
        cdo->Flags &= ~DO_DEVICE_INITIALIZING;
    }

    return STATUS_SUCCESS;
}
