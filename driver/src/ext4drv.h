#ifndef EXT4DRV_H
#define EXT4DRV_H

#include <ntifs.h>
#include <ntddk.h>
#include <ntstrsafe.h>
#include <wdmsec.h>

#include "../../ext4core/include/ext4_types.h"
#include "../../ext4core/include/ext4_core.h"
#include "../../ext4core/include/ext4_blkdev.h"

#define EXT4_TAG '4txE'
#define EXT4_VCB_MAGIC '4BCV'
#define EXT4_MAX_PATH 4096
#define EXT4_MAX_COMPONENT 255

typedef struct _EXT4_VCB {
    ULONG                   Magic;
    PDEVICE_OBJECT          DeviceObject;
    PDEVICE_OBJECT          TargetDevice;
    PVPB                    Vpb;
    ext4_fs_t               Ext4Fs;
    ext4_blkdev_t           BlkDev;
    ERESOURCE               VcbResource;
    LIST_ENTRY              FcbList;
    ULONG                   OpenCount;
    PFILE_OBJECT            VolumeLockFileObject;
    ULONG                   VolumeLockCount;
    ULONG                   SectorSize;
    BOOLEAN                 ReadOnly;
    BOOLEAN                 NeedsRecovery;
    BOOLEAN                 WriteError;
} EXT4_VCB, *PEXT4_VCB;

typedef struct _EXT4_FCB {
    FSRTL_ADVANCED_FCB_HEADER   Header;
    SECTION_OBJECT_POINTERS     SectionObjectPointers;
    ERESOURCE                   MainResource;
    ERESOURCE                   PagingIoResource;
    FAST_MUTEX                  HeaderMutex;
    PEXT4_VCB                   Vcb;
    ULONG                       InodeNo;
    ext4_inode_t                Inode;
    ULONG                       ReferenceCount;
    ULONG                       OpenHandleCount;
    SHARE_ACCESS                ShareAccess;
    LIST_ENTRY                  NextFcb;
    char                       *Path;        /* UTF-8, diawali '/' */
    BOOLEAN                     IsDirectory;
    BOOLEAN                     DeletePending;
    BOOLEAN                     Deleted;
} EXT4_FCB, *PEXT4_FCB;

typedef struct _EXT4_CCB {
    PEXT4_FCB                   Fcb;
    char                       *Path;        /* UTF-8 path untuk handle ini */
    ULONG                       DesiredAccess;
    ULONG                       DirectoryOffset;
    UNICODE_STRING              SearchPattern;
    BOOLEAN                     DeleteOnClose;
    BOOLEAN                     ShareAccessRemoved;
    BOOLEAN                     IsVolumeOpen;
} EXT4_CCB, *PEXT4_CCB;

/* Prototipe dispatch IRP */
DRIVER_INITIALIZE   DriverEntry;
DRIVER_UNLOAD       Ext4Unload;
DRIVER_DISPATCH     Ext4Dispatch;
DRIVER_DISPATCH     Ext4DeviceControl;
DRIVER_DISPATCH     Ext4FileSystemControl;
DRIVER_DISPATCH     Ext4Create;
DRIVER_DISPATCH     Ext4Close;
DRIVER_DISPATCH     Ext4Cleanup;
DRIVER_DISPATCH     Ext4Read;
DRIVER_DISPATCH     Ext4Write;
DRIVER_DISPATCH     Ext4QueryInformation;
DRIVER_DISPATCH     Ext4SetInformation;
DRIVER_DISPATCH     Ext4QueryVolumeInformation;
DRIVER_DISPATCH     Ext4SetVolumeInformation;
DRIVER_DISPATCH     Ext4DirectoryControl;
DRIVER_DISPATCH     Ext4FlushBuffers;
DRIVER_DISPATCH     Ext4Shutdown;

/* Helper fungsi */
NTSTATUS Ext4ReadAt(
    _In_ PEXT4_VCB Vcb,
    _In_ ULONGLONG Offset,
    _Out_writes_bytes_(Length) PVOID Buffer,
    _In_ ULONG Length
);

NTSTATUS Ext4WriteAt(
    _In_ PEXT4_VCB Vcb,
    _In_ ULONGLONG Offset,
    _In_reads_bytes_(Length) const VOID *Buffer,
    _In_ ULONG Length
);

NTSTATUS Ext4CreateFcb(
    _In_ PEXT4_VCB Vcb,
    _In_ ULONG InodeNo,
    _In_ const ext4_inode_t *Inode,
    _In_ const char *Path,
    _Out_ PEXT4_FCB *OutFcb
);

VOID Ext4DestroyFcb(_In_ PEXT4_FCB Fcb);

#endif /* EXT4DRV_H */
