/*
 * ext4drv.sys - WDM filesystem driver untuk Linux ext4.
 *
 * Mendukung baca/tulis melalui engine portable ext4core:
 *   - CREATE/OPEN/OVERWRITE/SUPERSEDE, DELETE_ON_CLOSE
 *   - READ/WRITE non-cached (FO_NO_INTERMEDIATE_BUFFERING)
 *   - QUERY/SET INFORMASI file, rename, truncate, sparse write
 *   - QUERY DIRECTORY (beberapa kelas informasi umum)
 *   - symlink sebagai reparse point (GET/SET_REPARSE_POINT, file symlink)
 *   - QUERY/SET VOLUME, FLUSH, SHUTDOWN
 *
 * Mode tulis hanya aktif bila registry value DWORD "AllowWrite" = 1 pada
 * service key ext4drv (atau subkey Parameters). Tanpa itu volume selalu
 * di-mount read-only. Engine ext4core tetap menolak filesystem yang kotor,
 * punya orphan, MMP, quota, project, bigalloc, inline_data, encrypt, casefold,
 * meta_bg, sparse_super2, atau journal yang tidak bersih.
 */

#include "ext4drv.h"
#include <ntdddisk.h>

#define EXT4_WRITE_ACCESS_MASK (FILE_WRITE_DATA | FILE_APPEND_DATA | \
                                FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | \
                                FILE_DELETE_CHILD | DELETE | \
                                WRITE_DAC | WRITE_OWNER)

#define EXT4_DATA_WRITE_MASK   (FILE_WRITE_DATA | FILE_APPEND_DATA | \
                                FILE_WRITE_EA | FILE_DELETE_CHILD)

#define EXT4_TIME_1601_TO_1970 116444736000000000LL

/* Nilai ini didefinisikan di WinBase.h user mode; header kernel tidak
 * mengekspornya, jadi salin konstanta ABI-nya di sini. */
#ifndef FILE_RENAME_FLAG_REPLACE_IF_EXISTS
#define FILE_RENAME_FLAG_REPLACE_IF_EXISTS       0x00000001
#endif
#ifndef FILE_DISPOSITION_FLAG_DELETE
#define FILE_DISPOSITION_FLAG_DELETE             0x00000001
#endif
#ifndef FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE
#define FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE 0x00000010
#endif

static UNICODE_STRING   Ext4RegistryPath;
static PDEVICE_OBJECT   Ext4ControlDevice = NULL;
static PDEVICE_OBJECT   Ext4ControlDeviceRef = NULL;
static volatile LONG    Ext4UnloadPrepared = 0;
static volatile LONG    Ext4UnloadStop = 0;
static volatile LONG    Ext4FileSystemRegistered = 0;
static volatile LONG    Ext4UnloadFlagUsable = 0;

/* Self-handle ke control device dan thread pemantau unload. Windows tidak
 * pernah memanggil DriverUnload selama driver filesystem masih memiliki
 * device object: "sc stop" hanya menandai setiap device dengan
 * DOE_UNLOAD_PENDING lalu service tetap STOP_PENDING. Thread ini menunggu
 * prepare-unload, membaca tanda itu dari DEVOBJ_EXTENSION, lalu melakukan
 * sendiri urutan unregister/hapus device dan melepas self-handle. Referensi
 * terakhir yang dilepas dengan ObDereferenceObjectDeferDelete membuat I/O
 * manager menghapus device terakhir dan memanggil Ext4Unload dari system
 * worker, bukan dari stack thread pemantau. */
static HANDLE           Ext4SelfHandle = NULL;
static PETHREAD         Ext4UnloadThread = NULL;
static KEVENT           Ext4UnloadRequest;
static ERESOURCE        Ext4MountResource;

#define EXT4_UUID_POOL_TAG '4txP'
#define EXT4_UUID_MAX_CHARS 64

#define EXT4_CONTROL_DEVICE_NAME L"\\Device\\ext4drv"
#define EXT4_CONTROL_DOS_NAME    L"\\DosDevices\\ext4drv"

/* Setup/uninstall mengirim IOCTL ini sebelum "sc stop". IOCTL hanya
 * memvalidasi bahwa tidak ada volume ter-mount dan membangunkan thread
 * pemantau; thread itulah yang menghapus control device setelah "sc stop"
 * menandainya. */
#define EXT4_IOCTL_PREPARE_UNLOAD \
    CTL_CODE(FILE_DEVICE_DISK_FILE_SYSTEM, 0x800, METHOD_BUFFERED, FILE_WRITE_ACCESS)

/* Kode lama yang terlanjur dikirim app 0.2.5 (FILE_READ_ACCESS). Tetap
 * diterima supaya update dari versi lama tidak gagal; app 0.2.6 memakai
 * kode di atas. */
#define EXT4_IOCTL_PREPARE_UNLOAD_READ \
    CTL_CODE(FILE_DEVICE_DISK_FILE_SYSTEM, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)

typedef struct _EXT4_WRITE_POLICY {
    BOOLEAN Allow;
    WCHAR   Uuid[EXT4_UUID_MAX_CHARS + 1];
    ULONG   UuidChars;
} EXT4_WRITE_POLICY;

static BOOLEAN Ext4ReadWritePolicy(_In_ PUNICODE_STRING RegistryPath,
                                   _Out_ EXT4_WRITE_POLICY *Policy);
static BOOLEAN Ext4UuidAllowed(const uint8_t *Uuid,
                               _In_ const EXT4_WRITE_POLICY *Policy);
static NTSTATUS Ext4Utf8ToUnicode(
    _In_reads_bytes_(Utf8Length) const char *Utf8,
    _In_ ULONG Utf8Length,
    _Out_writes_bytes_to_(MaxBytes, *ActualBytes) PWSTR Out,
    _In_ ULONG MaxBytes,
    _Out_ PULONG ActualBytes
);
static int Ext4RefreshFcb(_In_ PEXT4_VCB Vcb, _Inout_ PEXT4_FCB Fcb);
static NTSTATUS Ext4UnicodeToUtf8(_In_ PCUNICODE_STRING String,
                                  _Outptr_ char **OutUtf8);
static VOID Ext4UpdateFcbSizes(_In_ PEXT4_VCB Vcb, _Inout_ PEXT4_FCB Fcb,
                               _In_ const ext4_inode_t *Inode);
static VOID Ext4SetVpbLocked(_In_ PEXT4_VCB Vcb, _In_ BOOLEAN Locked);

/* ------------------------------------------------------------------ util */

static PVOID Ext4Alloc(SIZE_T Size) {
    if (Size == 0) Size = 1;
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, Size, EXT4_TAG);
}

static VOID Ext4Free(PVOID Ptr) {
    if (Ptr) ExFreePoolWithTag(Ptr, EXT4_TAG);
}

static NTSTATUS Ext4CompleteIrp(PIRP Irp, NTSTATUS Status, ULONG_PTR Information) {
    Irp->IoStatus.Status = Status;
    Irp->IoStatus.Information = Information;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return Status;
}

static NTSTATUS Ext4MapError(int Error) {
    switch (Error) {
    case EXT4_OK:               return STATUS_SUCCESS;
    case EXT4_ERR_IO:           return STATUS_IO_DEVICE_ERROR;
    case EXT4_ERR_CORRUPT:      return STATUS_FILE_CORRUPT_ERROR;
    case EXT4_ERR_NOT_SUPPORTED:return STATUS_NOT_SUPPORTED;
    case EXT4_ERR_NOT_FOUND:    return STATUS_OBJECT_NAME_NOT_FOUND;
    case EXT4_ERR_NOT_DIR:      return STATUS_NOT_A_DIRECTORY;
    case EXT4_ERR_NOMEM:        return STATUS_INSUFFICIENT_RESOURCES;
    case EXT4_ERR_INVAL:        return STATUS_INVALID_PARAMETER;
    case EXT4_ERR_EXISTS:       return STATUS_OBJECT_NAME_COLLISION;
    case EXT4_ERR_NO_SPACE:     return STATUS_DISK_FULL;
    case EXT4_ERR_NOT_EMPTY:    return STATUS_DIRECTORY_NOT_EMPTY;
    case EXT4_ERR_READ_ONLY:    return STATUS_MEDIA_WRITE_PROTECTED;
    case EXT4_ERR_LOOP:         return STATUS_REPARSE_POINT_NOT_RESOLVED;
    default:                    return STATUS_UNSUCCESSFUL;
    }
}

/* VPB flags dimiliki I/O manager dan diubah di bawah Vpb spinlock. */
static VOID Ext4SetVpbLocked(_In_ PEXT4_VCB Vcb, _In_ BOOLEAN Locked) {
    KIRQL Irql;

    if (!Vcb || !Vcb->Vpb) return;
    IoAcquireVpbSpinLock(&Irql);
    if (Locked) {
        Vcb->Vpb->Flags |= VPB_LOCKED;
    } else {
        Vcb->Vpb->Flags &= ~VPB_LOCKED;
    }
    IoReleaseVpbSpinLock(Irql);
}

static VOID Ext4UnixToTime(ULONG UnixTime, PLARGE_INTEGER OutTime) {
    OutTime->QuadPart = ((LONGLONG)UnixTime * 10000000LL) + EXT4_TIME_1601_TO_1970;
}

static ULONG Ext4TimeToUnix(const LARGE_INTEGER *Time) {
    LONGLONG Value;
    if (!Time || Time->QuadPart == 0 || Time->QuadPart == -1) return 0;
    Value = Time->QuadPart - EXT4_TIME_1601_TO_1970;
    if (Value <= 0) return 0;
    return (ULONG)(Value / 10000000LL);
}

static uint32_t Ext4NowUnix(void) {
    LARGE_INTEGER Now;
    LONGLONG Value;
    KeQuerySystemTime(&Now);
    Value = Now.QuadPart - EXT4_TIME_1601_TO_1970;
    if (Value <= 0) return 0;
    return (uint32_t)(Value / 10000000LL);
}

static uint64_t Ext4InodeSize(const ext4_inode_t *Inode) {
    return ((uint64_t)Inode->i_size_high << 32) | Inode->i_size_lo;
}

static void Ext4InodeSetSize(ext4_inode_t *Inode, uint64_t Size) {
    Inode->i_size_lo = (uint32_t)Size;
    Inode->i_size_high = (uint32_t)(Size >> 32);
}

static uint64_t Ext4TotalBlocks(const ext4_fs_t *Fs) {
    return ((uint64_t)Fs->sb.s_blocks_count_hi << 32) | Fs->sb.s_blocks_count_lo;
}

static uint64_t Ext4FreeBlocks(const ext4_fs_t *Fs) {
    return ((uint64_t)Fs->sb.s_free_blocks_count_hi << 32) | Fs->sb.s_free_blocks_count_lo;
}

static uint64_t Ext4AllocationSize(const ext4_fs_t *Fs, const ext4_inode_t *Inode) {
    uint64_t Size;
    uint64_t Unit;
    if ((Inode->i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR) return 0;
    Size = ((uint64_t)Inode->i_blocks_high << 32) | Inode->i_blocks_lo;
    /* Dengan HUGE_FILE, i_blocks dihitung dalam blok fs; selain itu 512-byte. */
    Size *= (Inode->i_flags & EXT4_HUGE_FILE_FL) ? Fs->block_size : 512;
    Unit = Fs->block_size ? Fs->block_size : 1;
    if (Size == 0) {
        Size = Ext4InodeSize(Inode);
    }
    return (Size + Unit - 1) & ~(Unit - 1);
}

static BOOLEAN Ext4InodeIsSymlink(const ext4_inode_t *Inode) {
    return (Inode->i_mode & EXT4_S_IFMT) == EXT4_S_IFLNK;
}

static ULONG Ext4FileAttributes(const ext4_inode_t *Inode) {
    ULONG Attributes;
    if ((Inode->i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR) {
        return FILE_ATTRIBUTE_DIRECTORY;
    }
    if (Ext4InodeIsSymlink(Inode)) {
        return FILE_ATTRIBUTE_REPARSE_POINT;
    }
    Attributes = FILE_ATTRIBUTE_NORMAL;
    if ((Inode->i_mode & 0222) == 0) {
        Attributes |= FILE_ATTRIBUTE_READONLY;
    }
    return Attributes;
}

/* --------------------------------------------------- symlink / reparse point */

/* Hitung komponen path absolut ext4: "/a/b" -> 2, "/" -> 0. */
static ULONG Ext4PathComponents(_In_z_ const char *Path) {
    ULONG Count = 0;
    const char *p = Path;

    while (p && *p) {
        while (*p == '/' || *p == '\\') p++;
        if (!*p) break;
        Count++;
        while (*p && *p != '/' && *p != '\\') p++;
    }
    return Count;
}

/* Bangun substitute name reparse point relatif terhadap direktori induk
 * symlink. Target absolut ext4 ("/usr/lib") diubah menjadi path relatif
 * ("..\\usr\\lib") supaya tidak membutuhkan drive letter volume. Target
 * relatif dipakai apa adanya dengan separator Windows. */
static NTSTATUS Ext4BuildSymlinkSubstitute(
    _In_z_ const char *LinkPath,
    _In_reads_(TargetLen) const char *Target,
    _In_ uint32_t TargetLen,
    _Outptr_ char **OutSubstitute
) {
    ULONG ParentDepth;
    ULONG Index;
    size_t Pos = 0;
    size_t Capacity;
    char *Out = NULL;
    char *Normalized = NULL;
    ULONG *Starts = NULL;
    ULONG Count = 0;
    ULONG NormLen = 0;
    BOOLEAN Absolute;

    *OutSubstitute = NULL;
    if (!Target || TargetLen == 0 || TargetLen > EXT4_MAX_PATH) {
        return STATUS_INVALID_PARAMETER;
    }

    Absolute = (Target[0] == '/' || Target[0] == '\\');
    ParentDepth = Ext4PathComponents(LinkPath);
    if (ParentDepth > 0) ParentDepth--;

    if (Absolute) {
        const char *p = Target;

        Normalized = (char *)Ext4Alloc(TargetLen + 1);
        Starts = (ULONG *)Ext4Alloc((TargetLen + 1) * sizeof(ULONG));
        if (!Normalized || !Starts) {
            Ext4Free(Normalized);
            Ext4Free(Starts);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        while (*p) {
            const char *Start;
            ULONG Length;

            while (*p == '/' || *p == '\\') p++;
            if (!*p) break;
            Start = p;
            while (*p && *p != '/' && *p != '\\') p++;
            Length = (ULONG)(p - Start);

            if (Length == 1 && Start[0] == '.') continue;
            if (Length == 2 && Start[0] == '.' && Start[1] == '.') {
                if (Count > 0) {
                    Count--;
                    NormLen = Starts[Count];
                }
                continue;
            }

            if (NormLen > 0) {
                Starts[Count++] = NormLen;
                Normalized[NormLen++] = '\\';
            } else {
                Starts[Count++] = 0;
            }
            RtlCopyMemory(Normalized + NormLen, Start, Length);
            NormLen += Length;
        }
        Normalized[NormLen] = '\0';
    }

    Capacity = ((size_t)ParentDepth * 3) + TargetLen + 3;
    Out = (char *)Ext4Alloc(Capacity);
    if (!Out) {
        Ext4Free(Normalized);
        Ext4Free(Starts);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (Absolute) {
        for (Index = 0; Index < ParentDepth; Index++) {
            if (Pos > 0) Out[Pos++] = '\\';
            Out[Pos++] = '.';
            Out[Pos++] = '.';
        }

        if (NormLen > 0) {
            if (Pos > 0) Out[Pos++] = '\\';
            RtlCopyMemory(Out + Pos, Normalized, NormLen);
            Pos += NormLen;
        } else if (Pos == 0) {
            /* Link di root dan target "/" -> "." (root volume). */
            Out[Pos++] = '.';
        }
    } else {
        size_t i;

        for (i = 0; i < TargetLen; i++) {
            char Ch = Target[i];
            if (Ch == '/') Ch = '\\';
            Out[Pos++] = Ch;
        }
    }

    if (Pos == 0) {
        Ext4Free(Out);
        Ext4Free(Normalized);
        Ext4Free(Starts);
        return STATUS_INVALID_PARAMETER;
    }
    Out[Pos] = '\0';

    Ext4Free(Normalized);
    Ext4Free(Starts);
    *OutSubstitute = Out;
    return STATUS_SUCCESS;
}

/* Bangun REPARSE_DATA_BUFFER symlink. Reserved diisi panjang suffix nama
 * yang belum diparse (dipakai I/O manager saat STATUS_REPARSE); untuk
 * FSCTL_GET_REPARSE_POINT nilainya 0. Buffer hasil dialokasikan dengan
 * Ext4Alloc dan harus dibebaskan pemanggil (atau diserahkan ke I/O manager
 * lewat Irp->Tail.Overlay.AuxiliaryBuffer). */
static NTSTATUS Ext4BuildSymlinkReparse(
    _In_z_ const char *LinkPath,
    _In_reads_(TargetLen) const char *Target,
    _In_ uint32_t TargetLen,
    _In_ USHORT Reserved,
    _Outptr_ PREPARSE_DATA_BUFFER *OutReparse,
    _Out_ PULONG OutLength
) {
    char *Substitute = NULL;
    WCHAR *SubstituteW = NULL;
    ULONG SubstituteBytes = 0;
    ULONG PathBytes;
    ULONG Total;
    PREPARSE_DATA_BUFFER Reparse;
    NTSTATUS Status;

    *OutReparse = NULL;
    *OutLength = 0;

    Status = Ext4BuildSymlinkSubstitute(LinkPath, Target, TargetLen,
                                        &Substitute);
    if (!NT_SUCCESS(Status)) return Status;

    SubstituteW = (WCHAR *)Ext4Alloc((strlen(Substitute) + 1) * sizeof(WCHAR));
    if (!SubstituteW) {
        Ext4Free(Substitute);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Status = Ext4Utf8ToUnicode(Substitute, (ULONG)strlen(Substitute),
                               SubstituteW,
                               (ULONG)((strlen(Substitute) + 1) * sizeof(WCHAR)),
                               &SubstituteBytes);
    Ext4Free(Substitute);
    if (!NT_SUCCESS(Status)) {
        Ext4Free(SubstituteW);
        return Status;
    }

    PathBytes = SubstituteBytes + sizeof(WCHAR) +
                SubstituteBytes + sizeof(WCHAR);
    Total = FIELD_OFFSET(REPARSE_DATA_BUFFER,
                         SymbolicLinkReparseBuffer.PathBuffer) + PathBytes;
    if (Total > MAXIMUM_REPARSE_DATA_BUFFER_SIZE) {
        Ext4Free(SubstituteW);
        return STATUS_IO_REPARSE_DATA_INVALID;
    }

    Reparse = (PREPARSE_DATA_BUFFER)Ext4Alloc(Total);
    if (!Reparse) {
        Ext4Free(SubstituteW);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(Reparse, Total);
    Reparse->ReparseTag = IO_REPARSE_TAG_SYMLINK;
    Reparse->ReparseDataLength = (USHORT)(
        Total - FIELD_OFFSET(REPARSE_DATA_BUFFER,
                             SymbolicLinkReparseBuffer));
    Reparse->Reserved = Reserved;
    Reparse->SymbolicLinkReparseBuffer.SubstituteNameOffset = 0;
    Reparse->SymbolicLinkReparseBuffer.SubstituteNameLength =
        (USHORT)SubstituteBytes;
    Reparse->SymbolicLinkReparseBuffer.PrintNameOffset =
        (USHORT)(SubstituteBytes + sizeof(WCHAR));
    Reparse->SymbolicLinkReparseBuffer.PrintNameLength =
        (USHORT)SubstituteBytes;
    Reparse->SymbolicLinkReparseBuffer.Flags = SYMLINK_FLAG_RELATIVE;
    RtlCopyMemory(Reparse->SymbolicLinkReparseBuffer.PathBuffer,
                  SubstituteW, SubstituteBytes);
    RtlCopyMemory((PUCHAR)Reparse->SymbolicLinkReparseBuffer.PathBuffer +
                      SubstituteBytes + sizeof(WCHAR),
                  SubstituteW, SubstituteBytes);

    Ext4Free(SubstituteW);
    *OutReparse = Reparse;
    *OutLength = Total;
    return STATUS_SUCCESS;
}

static NTSTATUS Ext4GetReparsePoint(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp
) {
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = Stack->FileObject;
    PEXT4_VCB Vcb = (PEXT4_VCB)DeviceObject->DeviceExtension;
    PEXT4_FCB Fcb = FileObject ? (PEXT4_FCB)FileObject->FsContext : NULL;
    ULONG OutputLength = Stack->Parameters.FileSystemControl.OutputBufferLength;
    PVOID Buffer = Irp->AssociatedIrp.SystemBuffer;
    char *Target = NULL;
    char *LinkPath = NULL;
    uint32_t TargetLen = 0;
    ULONG Total = 0;
    PREPARSE_DATA_BUFFER Reparse = NULL;
    NTSTATUS Status;
    int Error;

    if (DeviceObject == Ext4ControlDevice ||
        !Vcb || Vcb->Magic != EXT4_VCB_MAGIC ||
        !Fcb || !Fcb->Path || !Buffer) {
        return Ext4CompleteIrp(Irp, STATUS_INVALID_PARAMETER, 0);
    }

    ExAcquireResourceExclusiveLite(&Vcb->VcbResource, TRUE);
    Error = Ext4RefreshFcb(Vcb, Fcb);
    if (Error != EXT4_OK) {
        ExReleaseResourceLite(&Vcb->VcbResource);
        return Ext4CompleteIrp(Irp, Ext4MapError(Error), 0);
    }
    if (!Ext4InodeIsSymlink(&Fcb->Inode)) {
        ExReleaseResourceLite(&Vcb->VcbResource);
        return Ext4CompleteIrp(Irp, STATUS_NOT_A_REPARSE_POINT, 0);
    }

    Target = (char *)Ext4Alloc(EXT4_MAX_PATH + 1);
    LinkPath = (char *)Ext4Alloc(strlen(Fcb->Path) + 1);
    if (!Target || !LinkPath) {
        ExReleaseResourceLite(&Vcb->VcbResource);
        Ext4Free(Target);
        Ext4Free(LinkPath);
        return Ext4CompleteIrp(Irp, STATUS_INSUFFICIENT_RESOURCES, 0);
    }
    RtlCopyMemory(LinkPath, Fcb->Path, strlen(Fcb->Path) + 1);

    Error = ext4_readlink(&Vcb->Ext4Fs, Fcb->InodeNo, Target,
                          EXT4_MAX_PATH + 1, &TargetLen);
    ExReleaseResourceLite(&Vcb->VcbResource);
    if (Error != EXT4_OK) {
        Ext4Free(Target);
        Ext4Free(LinkPath);
        return Ext4CompleteIrp(Irp, Ext4MapError(Error), 0);
    }

    Status = Ext4BuildSymlinkReparse(LinkPath, Target, TargetLen, 0,
                                     &Reparse, &Total);
    Ext4Free(Target);
    Ext4Free(LinkPath);
    if (!NT_SUCCESS(Status)) return Ext4CompleteIrp(Irp, Status, 0);

    if (OutputLength < Total) {
        Ext4Free(Reparse);
        return Ext4CompleteIrp(Irp, STATUS_BUFFER_TOO_SMALL, Total);
    }

    RtlCopyMemory(Buffer, Reparse, Total);
    Ext4Free(Reparse);
    return Ext4CompleteIrp(Irp, STATUS_SUCCESS, Total);
}

/* Ambil target symlink dari REPARSE_DATA_BUFFER FSCTL_SET_REPARSE_POINT.
 * Target relatif disimpan apa adanya; target absolut hanya diterima bila
 * berada di volume ext4 ini (dibandingkan dengan nama DOS volume). */
static NTSTATUS Ext4SymlinkTargetFromReparse(
    _In_ PEXT4_VCB Vcb,
    _In_ const REPARSE_DATA_BUFFER *Reparse,
    _In_ ULONG InputLength,
    _Outptr_ char **OutTarget,
    _Out_ uint32_t *OutLength
) {
    ULONG DataLength;
    ULONG PathBytes;
    ULONG SubstituteOffset;
    ULONG SubstituteLength;
    ULONG PrintOffset;
    ULONG PrintLength;
    const WCHAR *Substitute;
    UNICODE_STRING Name;
    char *Utf8 = NULL;
    char *Target = NULL;
    size_t TargetLength;
    size_t Index;
    NTSTATUS Status;
    BOOLEAN Relative;

    *OutTarget = NULL;
    *OutLength = 0;
    if (!Vcb || !Reparse) return STATUS_INVALID_PARAMETER;

    if (InputLength < REPARSE_DATA_BUFFER_HEADER_SIZE) {
        return STATUS_IO_REPARSE_DATA_INVALID;
    }
    if (Reparse->ReparseTag != IO_REPARSE_TAG_SYMLINK) {
        return STATUS_NOT_SUPPORTED;
    }

    DataLength = Reparse->ReparseDataLength;
    if (DataLength < 12 || InputLength - REPARSE_DATA_BUFFER_HEADER_SIZE < DataLength) {
        return STATUS_IO_REPARSE_DATA_INVALID;
    }
    PathBytes = DataLength - 12;
    SubstituteOffset = Reparse->SymbolicLinkReparseBuffer.SubstituteNameOffset;
    SubstituteLength = Reparse->SymbolicLinkReparseBuffer.SubstituteNameLength;
    PrintOffset = Reparse->SymbolicLinkReparseBuffer.PrintNameOffset;
    PrintLength = Reparse->SymbolicLinkReparseBuffer.PrintNameLength;

    if ((SubstituteOffset & 1) || (SubstituteLength & 1) ||
        (PrintOffset & 1) || (PrintLength & 1)) {
        return STATUS_IO_REPARSE_DATA_INVALID;
    }
    if (SubstituteOffset > PathBytes ||
        SubstituteLength > PathBytes - SubstituteOffset ||
        PrintOffset > PathBytes || PrintLength > PathBytes - PrintOffset) {
        return STATUS_IO_REPARSE_DATA_INVALID;
    }
    if (SubstituteLength == 0) return STATUS_IO_REPARSE_DATA_INVALID;

    Substitute = (const WCHAR *)(
        (const UCHAR *)&Reparse->SymbolicLinkReparseBuffer.PathBuffer[0] +
        SubstituteOffset);
    if (Substitute[(SubstituteLength / sizeof(WCHAR)) - 1] == 0) {
        SubstituteLength -= sizeof(WCHAR);
    }
    if (SubstituteLength == 0) return STATUS_IO_REPARSE_DATA_INVALID;
    for (Index = 0; Index < SubstituteLength / sizeof(WCHAR); Index++) {
        if (Substitute[Index] == 0) return STATUS_IO_REPARSE_DATA_INVALID;
    }

    Relative = BooleanFlagOn(Reparse->SymbolicLinkReparseBuffer.Flags,
                             SYMLINK_FLAG_RELATIVE);
    if (!Relative) {
        UNICODE_STRING DosName;
        ULONG Skip;

        Status = IoVolumeDeviceToDosName(Vcb->DeviceObject, &DosName);
        if (!NT_SUCCESS(Status)) {
            DbgPrint("ext4drv: nama DOS volume tidak tersedia, target absolut ditolak\n");
            return STATUS_NOT_SUPPORTED;
        }
        if (DosName.Length == 0) {
            ExFreePool(DosName.Buffer);
            return STATUS_NOT_SUPPORTED;
        }

        Name.Buffer = (PWSTR)Substitute;
        Name.Length = (USHORT)SubstituteLength;
        Name.MaximumLength = (USHORT)SubstituteLength;
        if (!RtlPrefixUnicodeString(&DosName, &Name, TRUE)) {
            ExFreePool(DosName.Buffer);
            DbgPrint("ext4drv: target symlink absolut di luar volume ext4\n");
            return STATUS_NOT_SUPPORTED;
        }

        Skip = DosName.Length;
        if (Skip >= SubstituteLength ||
            Name.Buffer[(Name.Length / sizeof(WCHAR)) - 1] == 0) {
            ExFreePool(DosName.Buffer);
            return STATUS_IO_REPARSE_DATA_INVALID;
        }
        if (DosName.Buffer[(DosName.Length / sizeof(WCHAR)) - 1] == L'\\') {
            /* Nama DOS sudah menyertakan separator. */
        } else if (Substitute[Skip / sizeof(WCHAR)] == L'\\' ||
                   Substitute[Skip / sizeof(WCHAR)] == L'/') {
            Skip += sizeof(WCHAR);
        } else {
            ExFreePool(DosName.Buffer);
            return STATUS_NOT_SUPPORTED;
        }
        ExFreePool(DosName.Buffer);
        if (Skip >= SubstituteLength) return STATUS_IO_REPARSE_DATA_INVALID;

        Name.Buffer = (PWSTR)(Substitute + Skip / sizeof(WCHAR));
        Name.Length = (USHORT)(SubstituteLength - Skip);
        Name.MaximumLength = Name.Length;

        Status = Ext4UnicodeToUtf8(&Name, &Utf8);
        if (!NT_SUCCESS(Status)) return Status;
        TargetLength = strlen(Utf8);
        Target = (char *)Ext4Alloc(TargetLength + 2);
        if (!Target) {
            Ext4Free(Utf8);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        Target[0] = '/';
        for (Index = 0; Index < TargetLength; Index++) {
            char Ch = Utf8[Index];
            if (Ch == '\\') Ch = '/';
            Target[Index + 1] = Ch;
        }
        Target[TargetLength + 1] = '\0';
        TargetLength += 1;
        Ext4Free(Utf8);
    } else {
        Name.Buffer = (PWSTR)Substitute;
        Name.Length = (USHORT)SubstituteLength;
        Name.MaximumLength = (USHORT)SubstituteLength;
        Status = Ext4UnicodeToUtf8(&Name, &Utf8);
        if (!NT_SUCCESS(Status)) return Status;
        TargetLength = strlen(Utf8);
        Target = (char *)Ext4Alloc(TargetLength + 1);
        if (!Target) {
            Ext4Free(Utf8);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        for (Index = 0; Index < TargetLength; Index++) {
            char Ch = Utf8[Index];
            Target[Index] = (Ch == '\\') ? '/' : Ch;
        }
        Target[TargetLength] = '\0';
        Ext4Free(Utf8);
    }

    if (TargetLength == 0 || TargetLength > 4096) {
        Ext4Free(Target);
        return STATUS_IO_REPARSE_DATA_INVALID;
    }
    *OutTarget = Target;
    *OutLength = (uint32_t)TargetLength;
    return STATUS_SUCCESS;
}

static NTSTATUS Ext4SetReparsePoint(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp
) {
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = Stack->FileObject;
    PEXT4_VCB Vcb = (PEXT4_VCB)DeviceObject->DeviceExtension;
    PEXT4_FCB Fcb = FileObject ? (PEXT4_FCB)FileObject->FsContext : NULL;
    PEXT4_CCB Ccb = FileObject ? (PEXT4_CCB)FileObject->FsContext2 : NULL;
    ULONG InputLength = Stack->Parameters.FileSystemControl.InputBufferLength;
    PREPARSE_DATA_BUFFER Reparse =
        (PREPARSE_DATA_BUFFER)Irp->AssociatedIrp.SystemBuffer;
    char *Target = NULL;
    uint32_t TargetLength = 0;
    NTSTATUS Status;
    int Error;

    if (DeviceObject == Ext4ControlDevice ||
        !Vcb || Vcb->Magic != EXT4_VCB_MAGIC ||
        !Fcb || !Fcb->Path || !Reparse) {
        return Ext4CompleteIrp(Irp, STATUS_INVALID_PARAMETER, 0);
    }
    if (Vcb->ReadOnly) {
        return Ext4CompleteIrp(Irp, STATUS_MEDIA_WRITE_PROTECTED, 0);
    }
    if (Ccb && !(Ccb->DesiredAccess &
                 (FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA |
                  GENERIC_WRITE | GENERIC_ALL))) {
        return Ext4CompleteIrp(Irp, STATUS_ACCESS_DENIED, 0);
    }

    Status = Ext4SymlinkTargetFromReparse(Vcb, Reparse, InputLength,
                                          &Target, &TargetLength);
    if (!NT_SUCCESS(Status)) return Ext4CompleteIrp(Irp, Status, 0);

    ExAcquireResourceExclusiveLite(&Vcb->VcbResource, TRUE);
    Error = Ext4RefreshFcb(Vcb, Fcb);
    if (Error == EXT4_OK && Ext4InodeIsSymlink(&Fcb->Inode)) {
        /* FSCTL_SET_REPARSE_POINT pada symlink yang sudah ada: ganti target
         * pada inode yang sama (nlink 1). Blok slow lama dibebaskan. */
        Error = ext4_replace_symlink_path(&Vcb->Ext4Fs, Fcb->Path,
                                          Target, TargetLength);
    } else if (Error == EXT4_OK && Fcb->IsDirectory) {
        /* mklink /D: direktori kosong dikonversi menjadi symlink pada inode
         * yang sama. Engine menolak direktori tidak kosong dan root. */
        Error = ext4_convert_dir_symlink_path(&Vcb->Ext4Fs, Fcb->Path,
                                              Target, TargetLength);
    } else if (Error == EXT4_OK) {
        Error = ext4_convert_symlink_path(&Vcb->Ext4Fs, Fcb->Path,
                                          Target, TargetLength);
    }
    if (Error == EXT4_OK) {
        Error = ext4_read_inode(&Vcb->Ext4Fs, Fcb->InodeNo, &Fcb->Inode);
        if (Error == EXT4_OK) Ext4UpdateFcbSizes(Vcb, Fcb, &Fcb->Inode);
    }
    ExReleaseResourceLite(&Vcb->VcbResource);
    Ext4Free(Target);

    return Ext4CompleteIrp(Irp, Ext4MapError(Error), 0);
}

/* FSCTL_DELETE_REPARSE_POINT untuk symlink: ubah symlink menjadi file
 * reguler kosong pada inode yang sama (kebalikan FSCTL_SET_REPARSE_POINT).
 * Input harus tepat REPARSE_DATA_BUFFER_HEADER_SIZE dengan tag symlink dan
 * ReparseDataLength nol. Hardlink symlink ditolak agar alias lain tidak
 * ikut berubah. */
static NTSTATUS Ext4DeleteReparsePoint(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp
) {
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = Stack->FileObject;
    PEXT4_VCB Vcb = (PEXT4_VCB)DeviceObject->DeviceExtension;
    PEXT4_FCB Fcb = FileObject ? (PEXT4_FCB)FileObject->FsContext : NULL;
    PEXT4_CCB Ccb = FileObject ? (PEXT4_CCB)FileObject->FsContext2 : NULL;
    ULONG InputLength = Stack->Parameters.FileSystemControl.InputBufferLength;
    PREPARSE_DATA_BUFFER Reparse =
        (PREPARSE_DATA_BUFFER)Irp->AssociatedIrp.SystemBuffer;
    int Error;

    if (DeviceObject == Ext4ControlDevice ||
        !Vcb || Vcb->Magic != EXT4_VCB_MAGIC ||
        !Fcb || !Fcb->Path || !Reparse) {
        return Ext4CompleteIrp(Irp, STATUS_INVALID_PARAMETER, 0);
    }
    if (Vcb->ReadOnly) {
        return Ext4CompleteIrp(Irp, STATUS_MEDIA_WRITE_PROTECTED, 0);
    }
    if (Ccb && !(Ccb->DesiredAccess &
                 (FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA |
                  GENERIC_WRITE | GENERIC_ALL))) {
        return Ext4CompleteIrp(Irp, STATUS_ACCESS_DENIED, 0);
    }
    if (InputLength != REPARSE_DATA_BUFFER_HEADER_SIZE ||
        Reparse->ReparseDataLength != 0) {
        return Ext4CompleteIrp(Irp, STATUS_IO_REPARSE_DATA_INVALID, 0);
    }
    if (Reparse->ReparseTag != IO_REPARSE_TAG_SYMLINK) {
        return Ext4CompleteIrp(Irp, STATUS_IO_REPARSE_TAG_MISMATCH, 0);
    }

    ExAcquireResourceExclusiveLite(&Vcb->VcbResource, TRUE);
    Error = Ext4RefreshFcb(Vcb, Fcb);
    if (Error == EXT4_OK && !Ext4InodeIsSymlink(&Fcb->Inode)) {
        ExReleaseResourceLite(&Vcb->VcbResource);
        return Ext4CompleteIrp(Irp, STATUS_NOT_A_REPARSE_POINT, 0);
    }
    if (Error == EXT4_OK && Fcb->Inode.i_links_count != 1) {
        ExReleaseResourceLite(&Vcb->VcbResource);
        return Ext4CompleteIrp(Irp, STATUS_ACCESS_DENIED, 0);
    }
    if (Error == EXT4_OK) {
        Error = ext4_revert_symlink_path(&Vcb->Ext4Fs, Fcb->Path);
        if (Error == EXT4_OK) {
            Error = Ext4RefreshFcb(Vcb, Fcb);
        }
    }
    ExReleaseResourceLite(&Vcb->VcbResource);

    return Ext4CompleteIrp(Irp, Ext4MapError(Error), 0);
}

/* ----------------------------------------------------------- UTF-8 paths */

static NTSTATUS Ext4UnicodeToUtf8(_In_ PCUNICODE_STRING String, _Outptr_ char **OutUtf8) {
    ULONG MaxBytes;
    ULONG Written = 0;
    char *Buffer;
    NTSTATUS Status;

    *OutUtf8 = NULL;
    if (String->Length == 0) {
        Buffer = (char *)Ext4Alloc(1);
        if (!Buffer) return STATUS_INSUFFICIENT_RESOURCES;
        Buffer[0] = '\0';
        *OutUtf8 = Buffer;
        return STATUS_SUCCESS;
    }

    MaxBytes = ((ULONG)String->Length * 3) + 4;
    Buffer = (char *)Ext4Alloc(MaxBytes);
    if (!Buffer) return STATUS_INSUFFICIENT_RESOURCES;

    Status = RtlUnicodeToUTF8N(Buffer, MaxBytes - 1, &Written,
                               String->Buffer, String->Length);
    if (Status != STATUS_SUCCESS) {
        Ext4Free(Buffer);
        return STATUS_OBJECT_NAME_INVALID;
    }
    Buffer[Written] = '\0';
    *OutUtf8 = Buffer;
    return STATUS_SUCCESS;
}

static NTSTATUS Ext4Utf8ToUnicode(
    _In_reads_bytes_(Utf8Length) const char *Utf8,
    _In_ ULONG Utf8Length,
    _Out_writes_bytes_to_(MaxBytes, *ActualBytes) PWSTR Out,
    _In_ ULONG MaxBytes,
    _Out_ PULONG ActualBytes
) {
    NTSTATUS Status;
    ULONG i;

    *ActualBytes = 0;
    if (Utf8Length == 0) return STATUS_SUCCESS;
    if (MaxBytes < sizeof(WCHAR)) return STATUS_BUFFER_TOO_SMALL;

    Status = RtlUTF8ToUnicodeN(Out, MaxBytes, ActualBytes, Utf8, Utf8Length);
    if (Status == STATUS_SUCCESS) return STATUS_SUCCESS;

    if (Utf8Length > (MaxBytes / sizeof(WCHAR))) return STATUS_BUFFER_TOO_SMALL;
    for (i = 0; i < Utf8Length; i++) {
        Out[i] = (WCHAR)(UCHAR)Utf8[i];
    }
    *ActualBytes = Utf8Length * sizeof(WCHAR);
    return STATUS_SUCCESS;
}

static NTSTATUS Ext4NormalizePath(_In_z_ const char *Input, _Outptr_ char **OutPath) {
    size_t Length = strlen(Input);
    size_t i;
    size_t Out = 1;
    char *Buffer;

    *OutPath = NULL;
    if (Length > EXT4_MAX_PATH - 2) return STATUS_OBJECT_NAME_INVALID;

    Buffer = (char *)Ext4Alloc(Length + 2);
    if (!Buffer) return STATUS_INSUFFICIENT_RESOURCES;
    Buffer[0] = '/';

    i = 0;
    while (i < Length) {
        size_t Start;
        size_t ComponentLength;
        while (i < Length && (Input[i] == '/' || Input[i] == '\\')) i++;
        Start = i;
        while (i < Length && Input[i] != '/' && Input[i] != '\\') i++;
        ComponentLength = i - Start;
        if (ComponentLength == 0) continue;
        if (ComponentLength == 1 && Input[Start] == '.') continue;
        if (ComponentLength > EXT4_MAX_COMPONENT) {
            Ext4Free(Buffer);
            return STATUS_OBJECT_NAME_INVALID;
        }
        if (Out > 1) Buffer[Out++] = '/';
        RtlCopyMemory(Buffer + Out, Input + Start, ComponentLength);
        Out += ComponentLength;
    }
    Buffer[Out] = '\0';
    *OutPath = Buffer;
    return STATUS_SUCCESS;
}

/* Ganti *Path dengan path kanonik: semua symlink pada komponen tengah
 * diikuti, sedangkan komponen terakhir dipertahankan agar symlink final
 * tetap bisa dibuka sebagai reparse point oleh Ext4Create. Dipanggil dengan
 * VcbResource dipegang. */
static NTSTATUS Ext4ResolvePathLinks(_In_ PEXT4_VCB Vcb, _Inout_ char **Path) {
    char *Resolved;
    int Error;

    Resolved = (char *)Ext4Alloc(EXT4_MAX_PATH + 1);
    if (!Resolved) return STATUS_INSUFFICIENT_RESOURCES;

    Error = ext4_resolve_intermediate(&Vcb->Ext4Fs, *Path, Resolved,
                                      EXT4_MAX_PATH + 1);
    if (Error != EXT4_OK) {
        Ext4Free(Resolved);
        if (Error == EXT4_ERR_NOT_FOUND || Error == EXT4_ERR_NOT_DIR) {
            return STATUS_OBJECT_PATH_NOT_FOUND;
        }
        if (Error == EXT4_ERR_NO_SPACE) {
            return STATUS_IO_REPARSE_DATA_INVALID;
        }
        return Ext4MapError(Error);
    }

    Ext4Free(*Path);
    *Path = Resolved;
    return STATUS_SUCCESS;
}

static NTSTATUS Ext4BuildPath(_In_ PFILE_OBJECT FileObject, _Outptr_ char **OutPath,
                              _Out_ PBOOLEAN TrailingSeparator) {
    NTSTATUS Status;
    char *Name = NULL;
    char *Combined = NULL;
    const char *FullPath;
    size_t NameLength;

    *OutPath = NULL;
    if (TrailingSeparator) *TrailingSeparator = FALSE;

    Status = Ext4UnicodeToUtf8(&FileObject->FileName, &Name);
    if (!NT_SUCCESS(Status)) return Status;

    NameLength = strlen(Name);
    if (TrailingSeparator && NameLength > 0) {
        char Last = Name[NameLength - 1];
        *TrailingSeparator = (BOOLEAN)(Last == '\\' || Last == '/');
    }

    FullPath = Name;
    if (FileObject->RelatedFileObject != NULL &&
        NameLength > 0 && Name[0] != '\\' && Name[0] != '/') {
        PEXT4_FCB Related = (PEXT4_FCB)FileObject->RelatedFileObject->FsContext;
        size_t ParentLength;
        if (!Related || !Related->Path) {
            Ext4Free(Name);
            return STATUS_INVALID_PARAMETER;
        }
        ParentLength = strlen(Related->Path);
        Combined = (char *)Ext4Alloc(ParentLength + NameLength + 2);
        if (!Combined) {
            Ext4Free(Name);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlCopyMemory(Combined, Related->Path, ParentLength);
        if (ParentLength == 0 || Combined[ParentLength - 1] != '/') {
            Combined[ParentLength++] = '/';
        }
        RtlCopyMemory(Combined + ParentLength, Name, NameLength + 1);
        FullPath = Combined;
    }

    Status = Ext4NormalizePath(FullPath, OutPath);
    Ext4Free(Combined);
    Ext4Free(Name);
    return Status;
}

static NTSTATUS Ext4PathToUnicode(_In_z_ const char *Utf8Path,
                                  _Outptr_ PWSTR *OutBuffer,
                                  _Out_ PULONG OutBytes) {
    size_t Length = strlen(Utf8Path);
    ULONG MaxBytes;
    PWSTR Buffer;
    ULONG Actual = 0;
    NTSTATUS Status;
    size_t i;

    *OutBuffer = NULL;
    *OutBytes = 0;
    MaxBytes = (ULONG)((Length + 1) * sizeof(WCHAR));
    Buffer = (PWSTR)Ext4Alloc(MaxBytes);
    if (!Buffer) return STATUS_INSUFFICIENT_RESOURCES;

    Status = Ext4Utf8ToUnicode(Utf8Path, (ULONG)Length, Buffer,
                               MaxBytes - sizeof(WCHAR), &Actual);
    if (!NT_SUCCESS(Status)) {
        Ext4Free(Buffer);
        return Status;
    }
    for (i = 0; i < (Actual / sizeof(WCHAR)); i++) {
        if (Buffer[i] == L'/') Buffer[i] = L'\\';
    }
    *OutBuffer = Buffer;
    *OutBytes = Actual;
    return STATUS_SUCCESS;
}

static PEXT4_FCB Ext4FindFcbByInodeLocked(_In_ PEXT4_VCB Vcb, _In_ ULONG InodeNo) {
    PLIST_ENTRY Entry;
    for (Entry = Vcb->FcbList.Flink; Entry != &Vcb->FcbList; Entry = Entry->Flink) {
        PEXT4_FCB Fcb = CONTAINING_RECORD(Entry, EXT4_FCB, NextFcb);
        if (Fcb->InodeNo == InodeNo) return Fcb;
    }
    return NULL;
}

static PEXT4_FCB Ext4FindFcbByPathLocked(_In_ PEXT4_VCB Vcb, _In_z_ const char *Path) {
    PLIST_ENTRY Entry;
    for (Entry = Vcb->FcbList.Flink; Entry != &Vcb->FcbList; Entry = Entry->Flink) {
        PEXT4_FCB Fcb = CONTAINING_RECORD(Entry, EXT4_FCB, NextFcb);
        if (Fcb->Path && strcmp(Fcb->Path, Path) == 0) return Fcb;
    }
    return NULL;
}

static NTSTATUS Ext4ReplaceFcbPath(_Inout_ PEXT4_FCB Fcb, _In_z_ const char *Path) {
    size_t Length = strlen(Path) + 1;
    char *Copy = (char *)Ext4Alloc(Length);
    if (!Copy) return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(Copy, Path, Length);
    if (Fcb->Path) Ext4Free(Fcb->Path);
    Fcb->Path = Copy;
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------- block device */

static NTSTATUS Ext4RawRead(_In_ PDEVICE_OBJECT Target, _In_ ULONGLONG Offset,
                            _Out_writes_bytes_(Length) PVOID Buffer, _In_ ULONG Length) {
    KEVENT Event;
    PIRP Irp;
    IO_STATUS_BLOCK IoStatus;
    LARGE_INTEGER ByteOffset;
    NTSTATUS Status;

    if (!Target) return STATUS_INVALID_PARAMETER;
    if (Length == 0) return STATUS_SUCCESS;

    KeInitializeEvent(&Event, NotificationEvent, FALSE);
    ByteOffset.QuadPart = (LONGLONG)Offset;

    Irp = IoBuildSynchronousFsdRequest(IRP_MJ_READ, Target, Buffer, Length,
                                       &ByteOffset, &Event, &IoStatus);
    if (!Irp) return STATUS_INSUFFICIENT_RESOURCES;

    Status = IoCallDriver(Target, Irp);
    if (Status == STATUS_PENDING) {
        KeWaitForSingleObject(&Event, Executive, KernelMode, FALSE, NULL);
        Status = IoStatus.Status;
    }
    if (!NT_SUCCESS(Status)) return Status;
    if (IoStatus.Information != Length) return STATUS_IO_DEVICE_ERROR;
    return STATUS_SUCCESS;
}

static NTSTATUS Ext4RawWrite(_In_ PDEVICE_OBJECT Target, _In_ ULONGLONG Offset,
                             _In_reads_bytes_(Length) const VOID *Buffer,
                             _In_ ULONG Length) {
    KEVENT Event;
    PIRP Irp;
    IO_STATUS_BLOCK IoStatus;
    LARGE_INTEGER ByteOffset;
    NTSTATUS Status;

    if (!Target) return STATUS_INVALID_PARAMETER;
    if (Length == 0) return STATUS_SUCCESS;

    KeInitializeEvent(&Event, NotificationEvent, FALSE);
    ByteOffset.QuadPart = (LONGLONG)Offset;

    Irp = IoBuildSynchronousFsdRequest(IRP_MJ_WRITE, Target, (PVOID)Buffer, Length,
                                       &ByteOffset, &Event, &IoStatus);
    if (!Irp) return STATUS_INSUFFICIENT_RESOURCES;

    Status = IoCallDriver(Target, Irp);
    if (Status == STATUS_PENDING) {
        KeWaitForSingleObject(&Event, Executive, KernelMode, FALSE, NULL);
        Status = IoStatus.Status;
    }
    if (!NT_SUCCESS(Status)) return Status;
    if (IoStatus.Information != Length) return STATUS_IO_DEVICE_ERROR;
    return STATUS_SUCCESS;
}

static NTSTATUS Ext4RawFlush(_In_ PDEVICE_OBJECT Target) {
    KEVENT Event;
    PIRP Irp;
    IO_STATUS_BLOCK IoStatus;
    NTSTATUS Status;

    if (!Target) return STATUS_INVALID_PARAMETER;
    KeInitializeEvent(&Event, NotificationEvent, FALSE);

    Irp = IoBuildSynchronousFsdRequest(IRP_MJ_FLUSH_BUFFERS, Target, NULL, 0,
                                       NULL, &Event, &IoStatus);
    if (!Irp) return STATUS_INSUFFICIENT_RESOURCES;

    Status = IoCallDriver(Target, Irp);
    if (Status == STATUS_PENDING) {
        KeWaitForSingleObject(&Event, Executive, KernelMode, FALSE, NULL);
        Status = IoStatus.Status;
    }
    return Status;
}

NTSTATUS Ext4ReadAt(
    _In_ PEXT4_VCB Vcb,
    _In_ ULONGLONG Offset,
    _Out_writes_bytes_(Length) PVOID Buffer,
    _In_ ULONG Length
) {
    ULONG Sector = Vcb->SectorSize ? Vcb->SectorSize : 512;
    ULONGLONG Mask = (ULONGLONG)Sector - 1;
    ULONGLONG Start;
    ULONGLONG End;
    ULONG AlignedLength;
    PVOID Raw;
    PUCHAR Aligned;
    NTSTATUS Status;

    if (Length == 0) return STATUS_SUCCESS;
    if (!Buffer) return STATUS_INVALID_PARAMETER;
    if (Offset + Length < Offset) return STATUS_INVALID_PARAMETER;

    Start = Offset & ~Mask;
    End = (Offset + Length + Mask) & ~Mask;
    if (End - Start > 0xFFFFFFFFULL) return STATUS_INVALID_PARAMETER;
    AlignedLength = (ULONG)(End - Start);

    Raw = Ext4Alloc((SIZE_T)AlignedLength + Sector);
    if (!Raw) return STATUS_INSUFFICIENT_RESOURCES;
    Aligned = (PUCHAR)(((ULONG_PTR)Raw + Sector - 1) & ~((ULONG_PTR)Sector - 1));

    Status = Ext4RawRead(Vcb->TargetDevice, Start, Aligned, AlignedLength);
    if (NT_SUCCESS(Status)) {
        RtlCopyMemory(Buffer, Aligned + (ULONG)(Offset - Start), Length);
    }
    Ext4Free(Raw);
    return Status;
}

NTSTATUS Ext4WriteAt(
    _In_ PEXT4_VCB Vcb,
    _In_ ULONGLONG Offset,
    _In_reads_bytes_(Length) const VOID *Buffer,
    _In_ ULONG Length
) {
    ULONG Sector = Vcb->SectorSize ? Vcb->SectorSize : 512;
    ULONGLONG Mask = (ULONGLONG)Sector - 1;
    ULONGLONG Start;
    ULONGLONG End;
    ULONG AlignedLength;
    ULONG Delta;
    PVOID Raw;
    PUCHAR Aligned;
    NTSTATUS Status;

    if (Length == 0) return STATUS_SUCCESS;
    if (!Buffer) return STATUS_INVALID_PARAMETER;
    if (Offset + Length < Offset) return STATUS_INVALID_PARAMETER;

    Start = Offset & ~Mask;
    End = (Offset + Length + Mask) & ~Mask;
    if (End - Start > 0xFFFFFFFFULL) return STATUS_INVALID_PARAMETER;
    AlignedLength = (ULONG)(End - Start);
    Delta = (ULONG)(Offset - Start);

    Raw = Ext4Alloc((SIZE_T)AlignedLength + Sector);
    if (!Raw) return STATUS_INSUFFICIENT_RESOURCES;
    Aligned = (PUCHAR)(((ULONG_PTR)Raw + Sector - 1) & ~((ULONG_PTR)Sector - 1));

    if (Delta != 0 || Length != AlignedLength) {
        Status = Ext4RawRead(Vcb->TargetDevice, Start, Aligned, AlignedLength);
        if (!NT_SUCCESS(Status)) {
            Ext4Free(Raw);
            return Status;
        }
    }
    RtlCopyMemory(Aligned + Delta, Buffer, Length);
    Status = Ext4RawWrite(Vcb->TargetDevice, Start, Aligned, AlignedLength);
    Ext4Free(Raw);
    return Status;
}

static int Ext4BlkDevRead(ext4_blkdev_t *Dev, uint64_t Offset, void *Buf, uint32_t Len) {
    PEXT4_VCB Vcb = (PEXT4_VCB)Dev->ctx;
    return NT_SUCCESS(Ext4ReadAt(Vcb, Offset, Buf, Len)) ? 0 : -1;
}

static int Ext4BlkDevWrite(ext4_blkdev_t *Dev, uint64_t Offset, const void *Buf, uint32_t Len) {
    PEXT4_VCB Vcb = (PEXT4_VCB)Dev->ctx;
    if (Vcb->ReadOnly) return -1;
    if (!NT_SUCCESS(Ext4WriteAt(Vcb, Offset, Buf, Len))) {
        Vcb->WriteError = TRUE;
        Vcb->Ext4Fs.write_error = EXT4_ERR_IO;
        return -1;
    }
    return 0;
}

static int Ext4BlkDevFlush(ext4_blkdev_t *Dev) {
    PEXT4_VCB Vcb = (PEXT4_VCB)Dev->ctx;
    if (!Vcb->TargetDevice) return -1;
    if (!NT_SUCCESS(Ext4RawFlush(Vcb->TargetDevice))) {
        Vcb->WriteError = TRUE;
        Vcb->Ext4Fs.write_error = EXT4_ERR_IO;
        return -1;
    }
    return 0;
}

/* -------------------------------------------------------------- FCB/CCB */

static VOID Ext4UpdateFcbSizes(_In_ PEXT4_VCB Vcb, _Inout_ PEXT4_FCB Fcb,
                               _In_ const ext4_inode_t *Inode) {
    uint64_t Size;
    uint64_t Unit = Vcb->Ext4Fs.block_size ? Vcb->Ext4Fs.block_size : 1;

    Fcb->Inode = *Inode;
    Fcb->IsDirectory = (Inode->i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR;

    if (Fcb->IsDirectory) {
        Fcb->Header.FileSize.QuadPart = 0;
        Fcb->Header.AllocationSize.QuadPart = 0;
        Fcb->Header.ValidDataLength.QuadPart = 0;
        return;
    }

    Size = Ext4InodeSize(Inode);
    Fcb->Header.FileSize.QuadPart = (LONGLONG)Size;
    Fcb->Header.ValidDataLength.QuadPart = (LONGLONG)Size;
    Fcb->Header.AllocationSize.QuadPart =
        (LONGLONG)((Size + Unit - 1) & ~(Unit - 1));
}

static int Ext4RefreshFcb(_In_ PEXT4_VCB Vcb, _Inout_ PEXT4_FCB Fcb) {
    ext4_inode_t Inode;
    int Error = ext4_read_inode(&Vcb->Ext4Fs, Fcb->InodeNo, &Inode);
    if (Error == EXT4_OK) {
        Ext4UpdateFcbSizes(Vcb, Fcb, &Inode);
    }
    return Error;
}

static NTSTATUS Ext4CreateFcbLocked(
    _In_ PEXT4_VCB Vcb,
    _In_ ULONG InodeNo,
    _In_ const ext4_inode_t *Inode,
    _In_ const char *Path,
    _Out_ PEXT4_FCB *OutFcb
) {
    PEXT4_FCB Fcb;
    size_t PathLength;

    *OutFcb = NULL;
    Fcb = (PEXT4_FCB)Ext4Alloc(sizeof(EXT4_FCB));
    if (!Fcb) return STATUS_INSUFFICIENT_RESOURCES;

    RtlZeroMemory(Fcb, sizeof(*Fcb));
    Fcb->Vcb = Vcb;
    Fcb->InodeNo = InodeNo;
    Fcb->ReferenceCount = 1;
    Fcb->OpenHandleCount = 1;
    Fcb->IsDirectory = (Inode->i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR;

    ExInitializeFastMutex(&Fcb->HeaderMutex);
    FsRtlSetupAdvancedHeader(&Fcb->Header, &Fcb->HeaderMutex);
    ExInitializeResourceLite(&Fcb->MainResource);
    ExInitializeResourceLite(&Fcb->PagingIoResource);
    Fcb->Header.Resource = &Fcb->MainResource;
    Fcb->Header.PagingIoResource = &Fcb->PagingIoResource;
    Fcb->Header.IsFastIoPossible = FastIoIsNotPossible;
    Ext4UpdateFcbSizes(Vcb, Fcb, Inode);

    PathLength = strlen(Path) + 1;
    Fcb->Path = (char *)Ext4Alloc(PathLength);
    if (!Fcb->Path) {
        ExDeleteResourceLite(&Fcb->MainResource);
        ExDeleteResourceLite(&Fcb->PagingIoResource);
        Ext4Free(Fcb);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlCopyMemory(Fcb->Path, Path, PathLength);

    InsertTailList(&Vcb->FcbList, &Fcb->NextFcb);
    Vcb->OpenCount++;
    *OutFcb = Fcb;
    return STATUS_SUCCESS;
}

NTSTATUS Ext4CreateFcb(
    _In_ PEXT4_VCB Vcb,
    _In_ ULONG InodeNo,
    _In_ const ext4_inode_t *Inode,
    _In_ const char *Path,
    _Out_ PEXT4_FCB *OutFcb
) {
    NTSTATUS Status;
    ExAcquireResourceExclusiveLite(&Vcb->VcbResource, TRUE);
    Status = Ext4CreateFcbLocked(Vcb, InodeNo, Inode, Path, OutFcb);
    ExReleaseResourceLite(&Vcb->VcbResource);
    return Status;
}

VOID Ext4DestroyFcb(_In_ PEXT4_FCB Fcb) {
    PEXT4_VCB Vcb = Fcb->Vcb;

    RemoveEntryList(&Fcb->NextFcb);
    Vcb->OpenCount--;

    if (Fcb->Path) Ext4Free(Fcb->Path);
    ExDeleteResourceLite(&Fcb->MainResource);
    ExDeleteResourceLite(&Fcb->PagingIoResource);
    Ext4Free(Fcb);
}

static NTSTATUS Ext4SetDeletePendingLocked(_In_ PEXT4_VCB Vcb, _Inout_ PEXT4_FCB Fcb) {
    bool Empty = false;
    int Error;

    if (Vcb->ReadOnly) return STATUS_MEDIA_WRITE_PROTECTED;
    if (Fcb->InodeNo == EXT4_ROOT_INO) return STATUS_ACCESS_DENIED;
    if (Fcb->Deleted) return STATUS_FILE_DELETED;

    if (Fcb->IsDirectory) {
        Error = ext4_dir_is_empty(&Vcb->Ext4Fs, Fcb->InodeNo, &Empty);
        if (Error != EXT4_OK) return Ext4MapError(Error);
        if (!Empty) return STATUS_DIRECTORY_NOT_EMPTY;
    }

    Fcb->DeletePending = TRUE;
    return STATUS_SUCCESS;
}

static VOID Ext4TryDeleteLocked(_In_ PEXT4_VCB Vcb, _Inout_ PEXT4_FCB Fcb) {
    int Error;

    if (!Fcb->DeletePending || Fcb->Deleted) return;
    if (Fcb->OpenHandleCount != 0) return;
    if (!Fcb->Path) return;

    Error = ext4_unlink_path(&Vcb->Ext4Fs, Fcb->Path, Fcb->IsDirectory);
    if (Error == EXT4_OK) {
        Fcb->Deleted = TRUE;
    } else {
        Fcb->DeletePending = FALSE;
    }
}

/* --------------------------------------------------------------- create */

static BOOLEAN Ext4PathHasWildcard(_In_z_ const char *Path) {
    while (*Path) {
        if (*Path == '*' || *Path == '?' || *Path == ':') return TRUE;
        Path++;
    }
    return FALSE;
}

static NTSTATUS Ext4LockExistingFcbLocked(
    _In_ PEXT4_VCB Vcb,
    _In_ PFILE_OBJECT FileObject,
    _Inout_ PEXT4_FCB Fcb,
    _In_z_ const char *Path,
    _In_ const ext4_inode_t *Inode,
    _In_ ULONG CreateOptions,
    _In_ ULONG Disposition,
    _In_ ULONG DesiredAccess,
    _In_ ULONG ShareAccess,
    _Out_ PULONG DispositionResult,
    _Out_ PEXT4_CCB *OutCcb
) {
    PEXT4_CCB Ccb;
    NTSTATUS Status;
    BOOLEAN IsDirectory = (Inode->i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR;
    BOOLEAN WantDirectory = BooleanFlagOn(CreateOptions, FILE_DIRECTORY_FILE);
    BOOLEAN WantFile = BooleanFlagOn(CreateOptions, FILE_NON_DIRECTORY_FILE);
    BOOLEAN Overwrite = (Disposition == FILE_SUPERSEDE ||
                         Disposition == FILE_OVERWRITE ||
                         Disposition == FILE_OVERWRITE_IF);
    int Error;

    *OutCcb = NULL;

    if (Fcb->DeletePending || Fcb->Deleted) return STATUS_DELETE_PENDING;
    if (WantDirectory && WantFile) return STATUS_INVALID_PARAMETER;
    if (WantDirectory && !IsDirectory) return STATUS_NOT_A_DIRECTORY;
    if (WantFile && IsDirectory) return STATUS_FILE_IS_A_DIRECTORY;

    if (Disposition == FILE_CREATE) return STATUS_OBJECT_NAME_COLLISION;
    if (Overwrite && IsDirectory) return STATUS_ACCESS_DENIED;
    if (Overwrite && Vcb->ReadOnly) return STATUS_MEDIA_WRITE_PROTECTED;

    if ((DesiredAccess & EXT4_DATA_WRITE_MASK) && !IsDirectory &&
        (Inode->i_mode & 0222) == 0) {
        return STATUS_ACCESS_DENIED;
    }

    Status = IoCheckShareAccess(DesiredAccess, ShareAccess, FileObject,
                                &Fcb->ShareAccess, TRUE);
    if (!NT_SUCCESS(Status)) return Status;

    if (Overwrite) {
        Error = ext4_truncate(&Vcb->Ext4Fs, Fcb->InodeNo, 0);
        if (Error != EXT4_OK) {
            IoRemoveShareAccess(FileObject, &Fcb->ShareAccess);
            return Ext4MapError(Error);
        }
        Error = ext4_read_inode(&Vcb->Ext4Fs, Fcb->InodeNo, &Fcb->Inode);
        if (Error != EXT4_OK) {
            IoRemoveShareAccess(FileObject, &Fcb->ShareAccess);
            return Ext4MapError(Error);
        }
        Ext4UpdateFcbSizes(Vcb, Fcb, &Fcb->Inode);
        *DispositionResult = (Disposition == FILE_SUPERSEDE)
                                 ? FILE_SUPERSEDED
                                 : FILE_OVERWRITTEN;
    } else {
        *DispositionResult = FILE_OPENED;
    }

    Ccb = (PEXT4_CCB)Ext4Alloc(sizeof(EXT4_CCB));
    if (!Ccb) {
        IoRemoveShareAccess(FileObject, &Fcb->ShareAccess);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(Ccb, sizeof(*Ccb));
    Ccb->Fcb = Fcb;
    Ccb->DesiredAccess = DesiredAccess;
    *OutCcb = Ccb;

    if (Path) (void)Ext4ReplaceFcbPath(Fcb, Path);
    return STATUS_SUCCESS;
}

NTSTATUS Ext4Create(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = Stack->FileObject;
    PEXT4_VCB Vcb = (PEXT4_VCB)DeviceObject->DeviceExtension;
    PEXT4_FCB Fcb = NULL;
    PEXT4_CCB Ccb = NULL;
    char *Path = NULL;
    ext4_inode_t Inode;
    ext4_inode_t NewInode;
    uint32_t InodeNo = 0;
    uint32_t NewInodeNo = 0;
    NTSTATUS Status;
    BOOLEAN TrailingSeparator = FALSE;
    BOOLEAN VolumeOpen;
    ULONG CreateOptions;
    ULONG Disposition;
    ULONG DesiredAccess = 0;
    ULONG ShareAccess = 0;
    ULONG FileAttributes = 0;
    ULONG DispositionResult = FILE_OPENED;
    BOOLEAN Exists = FALSE;
    BOOLEAN NewFcb = FALSE;
    BOOLEAN CreatedFile = FALSE;
    int Error;

    if (!FileObject) return Ext4CompleteIrp(Irp, STATUS_INVALID_PARAMETER, 0);
    if (DeviceObject == Ext4ControlDevice) {
        /* Handle untuk IOCTL prepare-unload; bukan volume ext4. */
        return Ext4CompleteIrp(Irp, STATUS_SUCCESS, 0);
    }
    if (!Vcb || Vcb->Magic != EXT4_VCB_MAGIC) {
        return Ext4CompleteIrp(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }

    /* Open volume (\\.\X:) memakai nama kosong. Handle ini dipakai alat
     * seperti mountvol untuk FSCTL_LOCK_VOLUME/DISMOUNT_VOLUME, jadi akses
     * tulis tidak boleh ditolak hanya karena filesystem di-mount read-only. */
    VolumeOpen = (FileObject->FileName.Length == 0 &&
                  FileObject->RelatedFileObject == NULL);

    CreateOptions = Stack->Parameters.Create.Options & 0x00FFFFFF;
    Disposition = (Stack->Parameters.Create.Options >> 24) & 0xFF;
    if (Stack->Parameters.Create.SecurityContext) {
        DesiredAccess = Stack->Parameters.Create.SecurityContext->DesiredAccess;
    }
    ShareAccess = Stack->Parameters.Create.ShareAccess;
    FileAttributes = Stack->Parameters.Create.FileAttributes;

    if (BooleanFlagOn(CreateOptions, FILE_OPEN_BY_FILE_ID)) {
        return Ext4CompleteIrp(Irp, STATUS_NOT_SUPPORTED, 0);
    }

    Status = Ext4BuildPath(FileObject, &Path, &TrailingSeparator);
    if (!NT_SUCCESS(Status)) return Ext4CompleteIrp(Irp, Status, 0);

    if (strcmp(Path, "/") != 0 && Ext4PathHasWildcard(Path)) {
        Ext4Free(Path);
        return Ext4CompleteIrp(Irp, STATUS_OBJECT_NAME_INVALID, 0);
    }

    if (!VolumeOpen && Vcb->ReadOnly &&
        (((DesiredAccess & EXT4_WRITE_ACCESS_MASK) != 0) ||
         BooleanFlagOn(CreateOptions, FILE_DELETE_ON_CLOSE))) {
        Ext4Free(Path);
        return Ext4CompleteIrp(Irp, STATUS_MEDIA_WRITE_PROTECTED, 0);
    }

    ExAcquireResourceExclusiveLite(&Vcb->VcbResource, TRUE);

    /* Ikuti symlink pada komponen tengah path (mis. dirlink\file.txt).
     * Komponen terakhir tidak diikuti agar STATUS_REPARSE final tetap
     * ditangani di bawah dan FILE_OPEN_REPARSE_POINT tetap membuka link. */
    Status = Ext4ResolvePathLinks(Vcb, &Path);
    if (!NT_SUCCESS(Status)) {
        ExReleaseResourceLite(&Vcb->VcbResource);
        Ext4Free(Path);
        return Ext4CompleteIrp(Irp, Status, 0);
    }

    Error = ext4_resolve_path(&Vcb->Ext4Fs, Path, &InodeNo, &Inode);
    if (Error == EXT4_OK) {
        Exists = TRUE;
    } else if (Error != EXT4_ERR_NOT_FOUND) {
        ExReleaseResourceLite(&Vcb->VcbResource);
        Ext4Free(Path);
        return Ext4CompleteIrp(Irp, Ext4MapError(Error), 0);
    }

    if (Exists) {
        /* Symlink diikuti seperti Windows: open biasa mengembalikan
         * STATUS_REPARSE dan I/O manager mengulang create pada target.
         * FILE_OPEN_REPARSE_POINT membuka symlink itu sendiri, sedangkan
         * FILE_CREATE dibiarkan menghasilkan collision seperti biasa. */
        if (Ext4InodeIsSymlink(&Inode) &&
            !BooleanFlagOn(CreateOptions, FILE_OPEN_REPARSE_POINT) &&
            Disposition != FILE_CREATE) {
            char *Target = (char *)Ext4Alloc(EXT4_MAX_PATH + 1);
            uint32_t TargetLen = 0;
            PREPARSE_DATA_BUFFER Reparse = NULL;
            ULONG ReparseLength = 0;
            NTSTATUS ReparseStatus;

            if (!Target) {
                ExReleaseResourceLite(&Vcb->VcbResource);
                Ext4Free(Path);
                return Ext4CompleteIrp(Irp, STATUS_INSUFFICIENT_RESOURCES, 0);
            }
            Error = ext4_readlink(&Vcb->Ext4Fs, InodeNo, Target,
                                  EXT4_MAX_PATH + 1, &TargetLen);
            if (Error == EXT4_OK) {
                ReparseStatus = Ext4BuildSymlinkReparse(
                    Path, Target, TargetLen,
                    TrailingSeparator ? sizeof(WCHAR) : 0,
                    &Reparse, &ReparseLength);
            } else {
                ReparseStatus = Ext4MapError(Error);
            }
            Ext4Free(Target);
            ExReleaseResourceLite(&Vcb->VcbResource);
            Ext4Free(Path);
            if (!NT_SUCCESS(ReparseStatus)) {
                return Ext4CompleteIrp(Irp, ReparseStatus, 0);
            }

            Irp->Tail.Overlay.AuxiliaryBuffer = (PCHAR)Reparse;
            return Ext4CompleteIrp(Irp, STATUS_REPARSE,
                                   IO_REPARSE_TAG_SYMLINK);
        }

        /* Trailing separator pada symlink ditangani lewat STATUS_REPARSE di
         * atas; target yang bukan direktori akan ditolak saat create ulang.
         * Untuk inode non-symlink, separator tetap menuntut direktori. */
        if (TrailingSeparator && (Inode.i_mode & EXT4_S_IFMT) != EXT4_S_IFDIR) {
            ExReleaseResourceLite(&Vcb->VcbResource);
            Ext4Free(Path);
            return Ext4CompleteIrp(Irp, STATUS_NOT_A_DIRECTORY, 0);
        }

        /* Jangan pernah menulis isi symlink sebagai data file. Open untuk
         * delete/rename/atribut tetap diizinkan, termasuk handle
         * FILE_OPEN_REPARSE_POINT dengan akses tulis yang dibutuhkan
         * FSCTL_DELETE_REPARSE_POINT; IRP_MJ_WRITE dan truncate tetap
         * menolak inode symlink. Open biasa sudah mengembalikan
         * STATUS_REPARSE di atas (kecuali FILE_CREATE). */
        if (Ext4InodeIsSymlink(&Inode) && Disposition != FILE_CREATE &&
            ((!BooleanFlagOn(CreateOptions, FILE_OPEN_REPARSE_POINT) &&
              (DesiredAccess & (FILE_WRITE_DATA | FILE_APPEND_DATA |
                                FILE_WRITE_EA)) != 0) ||
             Disposition == FILE_OVERWRITE ||
             Disposition == FILE_OVERWRITE_IF ||
             Disposition == FILE_SUPERSEDE)) {
            ExReleaseResourceLite(&Vcb->VcbResource);
            Ext4Free(Path);
            return Ext4CompleteIrp(Irp, STATUS_ACCESS_DENIED, 0);
        }

        Fcb = Ext4FindFcbByInodeLocked(Vcb, InodeNo);
        if (Fcb) {
            if (Fcb->DeletePending || Fcb->Deleted) {
                ExReleaseResourceLite(&Vcb->VcbResource);
                Ext4Free(Path);
                return Ext4CompleteIrp(Irp, STATUS_DELETE_PENDING, 0);
            }
            Fcb->ReferenceCount++;
            Fcb->OpenHandleCount++;
        } else {
            Status = Ext4CreateFcbLocked(Vcb, InodeNo, &Inode, Path, &Fcb);
            if (!NT_SUCCESS(Status)) {
                ExReleaseResourceLite(&Vcb->VcbResource);
                Ext4Free(Path);
                return Ext4CompleteIrp(Irp, Status, 0);
            }
            NewFcb = TRUE;
        }

        Status = Ext4LockExistingFcbLocked(Vcb, FileObject, Fcb, Path, &Inode,
                                           CreateOptions, Disposition,
                                           DesiredAccess, ShareAccess,
                                           &DispositionResult, &Ccb);
        if (!NT_SUCCESS(Status)) {
            Fcb->ReferenceCount--;
            Fcb->OpenHandleCount--;
            if (NewFcb) Ext4DestroyFcb(Fcb);
            Fcb = NULL;
        }
    } else {
        if (Disposition == FILE_OPEN || Disposition == FILE_OVERWRITE) {
            Status = STATUS_OBJECT_NAME_NOT_FOUND;
        } else if (Vcb->ReadOnly) {
            Status = STATUS_MEDIA_WRITE_PROTECTED;
        } else {
            BOOLEAN IsDirectory = BooleanFlagOn(CreateOptions, FILE_DIRECTORY_FILE);
            uint16_t Perm = IsDirectory
                                ? ((FileAttributes & FILE_ATTRIBUTE_READONLY) ? 0555 : 0777)
                                : ((FileAttributes & FILE_ATTRIBUTE_READONLY) ? 0444 : 0666);

            Error = ext4_create_path(&Vcb->Ext4Fs, Path, Perm, IsDirectory,
                                     &NewInodeNo, &NewInode);
            if (Error != EXT4_OK) {
                Status = Ext4MapError(Error);
                if (Error == EXT4_ERR_NOT_FOUND) Status = STATUS_OBJECT_PATH_NOT_FOUND;
            } else {
                Status = Ext4CreateFcbLocked(Vcb, NewInodeNo, &NewInode, Path, &Fcb);
                if (!NT_SUCCESS(Status)) {
                    (void)ext4_unlink_path(&Vcb->Ext4Fs, Path, IsDirectory);
                } else {
                    CreatedFile = TRUE;
                    NewFcb = TRUE;
                    Status = IoCheckShareAccess(DesiredAccess, ShareAccess,
                                                FileObject, &Fcb->ShareAccess, TRUE);
                    if (NT_SUCCESS(Status)) {
                        Ccb = (PEXT4_CCB)Ext4Alloc(sizeof(EXT4_CCB));
                        if (!Ccb) {
                            IoRemoveShareAccess(FileObject, &Fcb->ShareAccess);
                            Status = STATUS_INSUFFICIENT_RESOURCES;
                        }
                    }
                    if (!NT_SUCCESS(Status)) {
                        Ext4DestroyFcb(Fcb);
                        Fcb = NULL;
                        (void)ext4_unlink_path(&Vcb->Ext4Fs, Path, IsDirectory);
                    } else {
                        RtlZeroMemory(Ccb, sizeof(*Ccb));
                        Ccb->Fcb = Fcb;
                        Ccb->DesiredAccess = DesiredAccess;
                        DispositionResult = FILE_CREATED;
                    }
                }
            }
        }
    }

    if (NT_SUCCESS(Status) && Ccb && BooleanFlagOn(CreateOptions, FILE_DELETE_ON_CLOSE)) {
        Status = Ext4SetDeletePendingLocked(Vcb, Fcb);
        if (NT_SUCCESS(Status)) {
            Ccb->DeleteOnClose = TRUE;
        } else {
            /* Batalkan open yang sudah tercatat agar tidak ada share/ref leak. */
            BOOLEAN WasDirectory = Fcb->IsDirectory;
            IoRemoveShareAccess(FileObject, &Fcb->ShareAccess);
            Ext4Free(Ccb);
            Ccb = NULL;
            if (Fcb->ReferenceCount > 0) Fcb->ReferenceCount--;
            if (Fcb->OpenHandleCount > 0) Fcb->OpenHandleCount--;
            if (Fcb->ReferenceCount == 0) {
                Ext4DestroyFcb(Fcb);
            }
            if (CreatedFile) {
                (void)ext4_unlink_path(&Vcb->Ext4Fs, Path, WasDirectory);
            }
            Fcb = NULL;
        }
    }

    ExReleaseResourceLite(&Vcb->VcbResource);
    Ext4Free(Path);

    if (!NT_SUCCESS(Status)) return Ext4CompleteIrp(Irp, Status, 0);

    if (Ccb) Ccb->IsVolumeOpen = VolumeOpen;
    FileObject->FsContext = Fcb;
    FileObject->FsContext2 = Ccb;
    FileObject->SectionObjectPointer = &Fcb->SectionObjectPointers;
    FileObject->Vpb = Vcb->Vpb;
    FileObject->Flags |= FO_NO_INTERMEDIATE_BUFFERING;

    return Ext4CompleteIrp(Irp, STATUS_SUCCESS, DispositionResult);
}


/* ---------------------------------------------------------- cleanup/close */

NTSTATUS Ext4Cleanup(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = Stack->FileObject;
    PEXT4_FCB Fcb = FileObject ? (PEXT4_FCB)FileObject->FsContext : NULL;
    PEXT4_CCB Ccb = FileObject ? (PEXT4_CCB)FileObject->FsContext2 : NULL;
    BOOLEAN SendUnlockNotification = FALSE;

    UNREFERENCED_PARAMETER(DeviceObject);

    if (Fcb) {
        PEXT4_VCB Vcb = Fcb->Vcb;
        ExAcquireResourceExclusiveLite(&Vcb->VcbResource, TRUE);

        if (Ccb && !Ccb->ShareAccessRemoved) {
            IoRemoveShareAccess(FileObject, &Fcb->ShareAccess);
            Ccb->ShareAccessRemoved = TRUE;
        }
        if (Ccb && Ccb->DeleteOnClose) {
            Fcb->DeletePending = TRUE;
        }
        if (Fcb->OpenHandleCount > 0) Fcb->OpenHandleCount--;
        Ext4TryDeleteLocked(Vcb, Fcb);

        /* Lepas lock volume bila handle pemilik ditutup tanpa unlock. */
        if (Vcb->VolumeLockFileObject == FileObject) {
            Vcb->VolumeLockFileObject = NULL;
            Vcb->VolumeLockCount = 0;
            Ext4SetVpbLocked(Vcb, FALSE);
            SendUnlockNotification = TRUE;
        }

        ExReleaseResourceLite(&Vcb->VcbResource);
    }

    if (SendUnlockNotification) {
        FsRtlNotifyVolumeEvent(FileObject, FSRTL_VOLUME_UNLOCK);
    }

    return Ext4CompleteIrp(Irp, STATUS_SUCCESS, 0);
}

NTSTATUS Ext4Close(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = Stack->FileObject;
    PEXT4_FCB Fcb = FileObject ? (PEXT4_FCB)FileObject->FsContext : NULL;
    PEXT4_CCB Ccb = FileObject ? (PEXT4_CCB)FileObject->FsContext2 : NULL;

    UNREFERENCED_PARAMETER(DeviceObject);

    if (Ccb) {
        if (Ccb->SearchPattern.Buffer) {
            ExFreePoolWithTag(Ccb->SearchPattern.Buffer, EXT4_TAG);
        }
        Ext4Free(Ccb);
        FileObject->FsContext2 = NULL;
    }

    if (Fcb) {
        PEXT4_VCB Vcb = Fcb->Vcb;
        ExAcquireResourceExclusiveLite(&Vcb->VcbResource, TRUE);
        if (Fcb->ReferenceCount > 0) Fcb->ReferenceCount--;
        if (Fcb->ReferenceCount == 0) {
            Ext4DestroyFcb(Fcb);
        }
        ExReleaseResourceLite(&Vcb->VcbResource);
        FileObject->FsContext = NULL;
    }

    return Ext4CompleteIrp(Irp, STATUS_SUCCESS, 0);
}

/* ------------------------------------------------------------ read/write */

static PVOID Ext4GetIrpBuffer(_In_ PIRP Irp) {
    if (Irp->MdlAddress) {
        return MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority);
    }
    return Irp->UserBuffer;
}

NTSTATUS Ext4Read(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = Stack->FileObject;
    PEXT4_VCB Vcb = (PEXT4_VCB)DeviceObject->DeviceExtension;
    PEXT4_FCB Fcb = FileObject ? (PEXT4_FCB)FileObject->FsContext : NULL;
    ULONG Length = Stack->Parameters.Read.Length;
    LONGLONG Offset = Stack->Parameters.Read.ByteOffset.QuadPart;
    PVOID Buffer;
    uint32_t BytesRead = 0;
    int Error;
    NTSTATUS Status;

    if (!Fcb || Fcb->IsDirectory) return Ext4CompleteIrp(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    if (Offset < 0) return Ext4CompleteIrp(Irp, STATUS_INVALID_PARAMETER, 0);
    if (Length == 0) return Ext4CompleteIrp(Irp, STATUS_SUCCESS, 0);

    Buffer = Ext4GetIrpBuffer(Irp);
    if (!Buffer) return Ext4CompleteIrp(Irp, STATUS_INVALID_USER_BUFFER, 0);

    ExAcquireResourceExclusiveLite(&Vcb->VcbResource, TRUE);
    Error = Ext4RefreshFcb(Vcb, Fcb);
    if (Error == EXT4_OK) {
        Error = ext4_read_file(&Vcb->Ext4Fs, &Fcb->Inode, (uint64_t)Offset,
                               Buffer, Length, &BytesRead);
    }
    ExReleaseResourceLite(&Vcb->VcbResource);

    Status = Ext4MapError(Error);
    return Ext4CompleteIrp(Irp, Status, BytesRead);
}

NTSTATUS Ext4Write(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = Stack->FileObject;
    PEXT4_VCB Vcb = (PEXT4_VCB)DeviceObject->DeviceExtension;
    PEXT4_FCB Fcb = FileObject ? (PEXT4_FCB)FileObject->FsContext : NULL;
    ULONG Length = Stack->Parameters.Write.Length;
    LONGLONG Offset = Stack->Parameters.Write.ByteOffset.QuadPart;
    PVOID Buffer;
    uint32_t Written = 0;
    int Error;
    NTSTATUS Status;

    if (!Fcb || Fcb->IsDirectory) return Ext4CompleteIrp(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    if (Ext4InodeIsSymlink(&Fcb->Inode)) {
        return Ext4CompleteIrp(Irp, STATUS_ACCESS_DENIED, 0);
    }
    if (Vcb->ReadOnly) return Ext4CompleteIrp(Irp, STATUS_MEDIA_WRITE_PROTECTED, 0);
    if (Fcb->Deleted) return Ext4CompleteIrp(Irp, STATUS_FILE_DELETED, 0);
    if (Length == 0) return Ext4CompleteIrp(Irp, STATUS_SUCCESS, 0);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return Ext4CompleteIrp(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);

    Buffer = Ext4GetIrpBuffer(Irp);
    if (!Buffer) return Ext4CompleteIrp(Irp, STATUS_INVALID_USER_BUFFER, 0);

    ExAcquireResourceExclusiveLite(&Vcb->VcbResource, TRUE);
    Error = Ext4RefreshFcb(Vcb, Fcb);
    if (Error == EXT4_OK) {
        if (Offset == -1) {
            Offset = Fcb->Header.FileSize.QuadPart;
        }
        if (Offset < 0) {
            Error = EXT4_ERR_INVAL;
        } else {
            Error = ext4_write_file(&Vcb->Ext4Fs, Fcb->InodeNo, (uint64_t)Offset,
                                    Buffer, Length, &Written);
        }
        if (Error == EXT4_OK) {
            (void)Ext4RefreshFcb(Vcb, Fcb);
        }
    }
    ExReleaseResourceLite(&Vcb->VcbResource);

    Status = Ext4MapError(Error);
    return Ext4CompleteIrp(Irp, Status, Written);
}

/* -------------------------------------------------------- query file info */

NTSTATUS Ext4QueryInformation(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = Stack->FileObject;
    PEXT4_VCB Vcb = (PEXT4_VCB)DeviceObject->DeviceExtension;
    PEXT4_FCB Fcb = FileObject ? (PEXT4_FCB)FileObject->FsContext : NULL;
    FILE_INFORMATION_CLASS InfoClass = Stack->Parameters.QueryFile.FileInformationClass;
    ULONG Length = Stack->Parameters.QueryFile.Length;
    PVOID Buffer = Irp->AssociatedIrp.SystemBuffer;
    NTSTATUS Status = STATUS_SUCCESS;
    ULONG BytesWritten = 0;
    int Error;

    if (!Fcb || !Buffer) return Ext4CompleteIrp(Irp, STATUS_INVALID_PARAMETER, 0);

    ExAcquireResourceExclusiveLite(&Vcb->VcbResource, TRUE);
    Error = Ext4RefreshFcb(Vcb, Fcb);
    if (Error != EXT4_OK) {
        ExReleaseResourceLite(&Vcb->VcbResource);
        return Ext4CompleteIrp(Irp, Ext4MapError(Error), 0);
    }

    switch (InfoClass) {
    case FileBasicInformation: {
        PFILE_BASIC_INFORMATION Info;
        if (Length < sizeof(FILE_BASIC_INFORMATION)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        Info = (PFILE_BASIC_INFORMATION)Buffer;
        Ext4UnixToTime(Fcb->Inode.i_crtime ? Fcb->Inode.i_crtime : Fcb->Inode.i_ctime, &Info->CreationTime);
        Ext4UnixToTime(Fcb->Inode.i_atime, &Info->LastAccessTime);
        Ext4UnixToTime(Fcb->Inode.i_mtime, &Info->LastWriteTime);
        Ext4UnixToTime(Fcb->Inode.i_ctime, &Info->ChangeTime);
        Info->FileAttributes = Ext4FileAttributes(&Fcb->Inode);
        BytesWritten = sizeof(FILE_BASIC_INFORMATION);
        break;
    }
    case FileStandardInformation: {
        PFILE_STANDARD_INFORMATION Info;
        if (Length < sizeof(FILE_STANDARD_INFORMATION)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        Info = (PFILE_STANDARD_INFORMATION)Buffer;
        Info->AllocationSize.QuadPart = Fcb->Header.AllocationSize.QuadPart;
        Info->EndOfFile.QuadPart = Fcb->Header.FileSize.QuadPart;
        Info->NumberOfLinks = Fcb->Inode.i_links_count;
        Info->DeletePending = Fcb->DeletePending;
        Info->Directory = Fcb->IsDirectory;
        BytesWritten = sizeof(FILE_STANDARD_INFORMATION);
        break;
    }
    case FileInternalInformation: {
        PFILE_INTERNAL_INFORMATION Info;
        if (Length < sizeof(FILE_INTERNAL_INFORMATION)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        Info = (PFILE_INTERNAL_INFORMATION)Buffer;
        Info->IndexNumber.QuadPart = Fcb->InodeNo;
        BytesWritten = sizeof(FILE_INTERNAL_INFORMATION);
        break;
    }
    case FileEaInformation: {
        PFILE_EA_INFORMATION Info;
        if (Length < sizeof(FILE_EA_INFORMATION)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        Info = (PFILE_EA_INFORMATION)Buffer;
        Info->EaSize = 0;
        BytesWritten = sizeof(FILE_EA_INFORMATION);
        break;
    }
    case FilePositionInformation: {
        PFILE_POSITION_INFORMATION Info;
        if (Length < sizeof(FILE_POSITION_INFORMATION)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        Info = (PFILE_POSITION_INFORMATION)Buffer;
        Info->CurrentByteOffset = FileObject->CurrentByteOffset;
        BytesWritten = sizeof(FILE_POSITION_INFORMATION);
        break;
    }
    case FileNetworkOpenInformation: {
        PFILE_NETWORK_OPEN_INFORMATION Info;
        if (Length < sizeof(FILE_NETWORK_OPEN_INFORMATION)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        Info = (PFILE_NETWORK_OPEN_INFORMATION)Buffer;
        Ext4UnixToTime(Fcb->Inode.i_crtime ? Fcb->Inode.i_crtime : Fcb->Inode.i_ctime, &Info->CreationTime);
        Ext4UnixToTime(Fcb->Inode.i_atime, &Info->LastAccessTime);
        Ext4UnixToTime(Fcb->Inode.i_mtime, &Info->LastWriteTime);
        Ext4UnixToTime(Fcb->Inode.i_ctime, &Info->ChangeTime);
        Info->AllocationSize.QuadPart = Fcb->Header.AllocationSize.QuadPart;
        Info->EndOfFile.QuadPart = Fcb->Header.FileSize.QuadPart;
        Info->FileAttributes = Ext4FileAttributes(&Fcb->Inode);
        BytesWritten = sizeof(FILE_NETWORK_OPEN_INFORMATION);
        break;
    }
    case FileAttributeTagInformation: {
        PFILE_ATTRIBUTE_TAG_INFORMATION Info;
        if (Length < sizeof(FILE_ATTRIBUTE_TAG_INFORMATION)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        Info = (PFILE_ATTRIBUTE_TAG_INFORMATION)Buffer;
        Info->FileAttributes = Ext4FileAttributes(&Fcb->Inode);
        Info->ReparseTag = Ext4InodeIsSymlink(&Fcb->Inode)
                               ? IO_REPARSE_TAG_SYMLINK
                               : 0;
        BytesWritten = sizeof(FILE_ATTRIBUTE_TAG_INFORMATION);
        break;
    }
    case FileNameInformation: {
        PFILE_NAME_INFORMATION Info = (PFILE_NAME_INFORMATION)Buffer;
        PWSTR UnicodePath = NULL;
        ULONG PathBytes = 0;
        ULONG Required;
        if (Length < (ULONG)FIELD_OFFSET(FILE_NAME_INFORMATION, FileName)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        Status = Ext4PathToUnicode(Fcb->Path, &UnicodePath, &PathBytes);
        if (!NT_SUCCESS(Status)) break;
        Required = FIELD_OFFSET(FILE_NAME_INFORMATION, FileName) + PathBytes;
        Info->FileNameLength = PathBytes;
        if (Length < Required) {
            Status = STATUS_BUFFER_OVERFLOW;
            BytesWritten = FIELD_OFFSET(FILE_NAME_INFORMATION, FileName);
        } else {
            RtlCopyMemory(Info->FileName, UnicodePath, PathBytes);
            BytesWritten = Required;
        }
        Ext4Free(UnicodePath);
        break;
    }
    case FileAlternateNameInformation:
        Status = STATUS_OBJECT_NAME_NOT_FOUND;
        break;
    default:
        Status = STATUS_INVALID_INFO_CLASS;
        break;
    }

    ExReleaseResourceLite(&Vcb->VcbResource);
    return Ext4CompleteIrp(Irp, Status, BytesWritten);
}

/* ---------------------------------------------------------- set file info */

static NTSTATUS Ext4SetBasicInformation(
    _In_ PEXT4_VCB Vcb, _Inout_ PEXT4_FCB Fcb, _In_ PFILE_BASIC_INFORMATION Info
) {
    ext4_inode_t Inode;
    int Error;
    BOOLEAN Changed = FALSE;
    ULONG Value;

    if (Vcb->ReadOnly) return STATUS_MEDIA_WRITE_PROTECTED;
    Error = ext4_read_inode(&Vcb->Ext4Fs, Fcb->InodeNo, &Inode);
    if (Error != EXT4_OK) return Ext4MapError(Error);

    Value = Ext4TimeToUnix(&Info->LastWriteTime);
    if (Value) { Inode.i_mtime = Value; Changed = TRUE; }
    Value = Ext4TimeToUnix(&Info->LastAccessTime);
    if (Value) { Inode.i_atime = Value; Changed = TRUE; }
    Value = Ext4TimeToUnix(&Info->ChangeTime);
    if (Value) { Inode.i_ctime = Value; Changed = TRUE; }
    if (Info->CreationTime.QuadPart != 0 && Info->CreationTime.QuadPart != -1 &&
        Vcb->Ext4Fs.inode_size > EXT4_GOOD_OLD_INODE_SIZE) {
        Value = Ext4TimeToUnix(&Info->CreationTime);
        if (Value) { Inode.i_crtime = Value; Changed = TRUE; }
    }

    if (Info->FileAttributes != 0 && !Fcb->IsDirectory) {
        BOOLEAN ReadOnly = BooleanFlagOn(Info->FileAttributes, FILE_ATTRIBUTE_READONLY);
        if (ReadOnly) {
            Inode.i_mode = (uint16_t)(Inode.i_mode & ~0222);
        } else {
            Inode.i_mode = (uint16_t)(Inode.i_mode | 0222);
        }
        Changed = TRUE;
    }

    if (!Changed) return STATUS_SUCCESS;
    Inode.i_ctime = Ext4NowUnix();
    Error = ext4_write_inode(&Vcb->Ext4Fs, Fcb->InodeNo, &Inode);
    if (Error != EXT4_OK) return Ext4MapError(Error);
    Error = ext4_commit(&Vcb->Ext4Fs);
    if (Error != EXT4_OK) return Ext4MapError(Error);
    Ext4UpdateFcbSizes(Vcb, Fcb, &Inode);
    return STATUS_SUCCESS;
}

static NTSTATUS Ext4SetRenameInformation(
    _In_ PEXT4_VCB Vcb, _Inout_ PEXT4_FCB Fcb, _In_ PVOID Buffer, _In_ ULONG Length,
    _In_ BOOLEAN IsEx
) {
    typedef struct _EXT4_RENAME_INFO {
        ULONG Flags;
        HANDLE RootDirectory;
        ULONG FileNameLength;
        WCHAR FileName[1];
    } EXT4_RENAME_INFO, *PEXT4_RENAME_INFO;

    PEXT4_RENAME_INFO Info = (PEXT4_RENAME_INFO)Buffer;
    UNICODE_STRING NewName;
    char *Utf8 = NULL;
    char *NewPath = NULL;
    char *OldPath = NULL;
    NTSTATUS Status;
    BOOLEAN Replace;
    size_t OldLength;
    PLIST_ENTRY Entry;
    int Error;

    if (Vcb->ReadOnly) return STATUS_MEDIA_WRITE_PROTECTED;
    if (Length < (ULONG)FIELD_OFFSET(EXT4_RENAME_INFO, FileName)) return STATUS_INVALID_PARAMETER;
    if (Info->RootDirectory != NULL) return STATUS_NOT_SUPPORTED;
    if (Info->FileNameLength == 0 || (Info->FileNameLength & 1) ||
        Info->FileNameLength > 65534) return STATUS_INVALID_PARAMETER;
    if (Length < (ULONG)FIELD_OFFSET(EXT4_RENAME_INFO, FileName) + Info->FileNameLength) {
        return STATUS_INVALID_PARAMETER;
    }

    Replace = IsEx ? BooleanFlagOn(Info->Flags, FILE_RENAME_FLAG_REPLACE_IF_EXISTS)
                   : (Info->Flags & 0xFF) != 0;

    NewName.Buffer = Info->FileName;
    NewName.Length = (USHORT)Info->FileNameLength;
    NewName.MaximumLength = (USHORT)Info->FileNameLength;

    Status = Ext4UnicodeToUtf8(&NewName, &Utf8);
    if (!NT_SUCCESS(Status)) return Status;
    Status = Ext4NormalizePath(Utf8, &NewPath);
    Ext4Free(Utf8);
    if (!NT_SUCCESS(Status)) return Status;

    Status = Ext4ResolvePathLinks(Vcb, &NewPath);
    if (!NT_SUCCESS(Status)) {
        Ext4Free(NewPath);
        return Status;
    }

    if (strcmp(NewPath, "/") == 0) {
        Ext4Free(NewPath);
        return STATUS_ACCESS_DENIED;
    }
    if (!Fcb->Path) {
        Ext4Free(NewPath);
        return STATUS_INVALID_PARAMETER;
    }
    if (strcmp(Fcb->Path, NewPath) == 0) {
        Ext4Free(NewPath);
        return STATUS_SUCCESS;
    }

    if (Fcb->IsDirectory) {
        OldLength = strlen(Fcb->Path);
        if (strncmp(NewPath, Fcb->Path, OldLength) == 0 &&
            NewPath[OldLength] == '/') {
            Ext4Free(NewPath);
            return STATUS_ACCESS_DENIED;
        }
    }

    {
        PEXT4_FCB Destination = Ext4FindFcbByPathLocked(Vcb, NewPath);
        if (Destination && Destination != Fcb &&
            (Destination->OpenHandleCount > 0 || Destination->DeletePending)) {
            Ext4Free(NewPath);
            return STATUS_ACCESS_DENIED;
        }
    }

    OldLength = strlen(Fcb->Path);
    OldPath = (char *)Ext4Alloc(OldLength + 1);
    if (!OldPath) {
        Ext4Free(NewPath);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlCopyMemory(OldPath, Fcb->Path, OldLength + 1);

    Error = ext4_rename_path(&Vcb->Ext4Fs, OldPath, NewPath, Replace);
    if (Error != EXT4_OK) {
        Ext4Free(OldPath);
        Ext4Free(NewPath);
        return Ext4MapError(Error);
    }

    /* Perbarui path FCB sumber dan seluruh FCB turunannya. Gunakan snapshot
     * OldPath karena Fcb->Path bisa berubah lebih dulu dalam loop. */
    for (Entry = Vcb->FcbList.Flink; Entry != &Vcb->FcbList; Entry = Entry->Flink) {
        PEXT4_FCB Current = CONTAINING_RECORD(Entry, EXT4_FCB, NextFcb);
        if (!Current->Path) continue;
        if (strcmp(Current->Path, OldPath) == 0) {
            (void)Ext4ReplaceFcbPath(Current, NewPath);
        } else if (Fcb->IsDirectory &&
                   strncmp(Current->Path, OldPath, OldLength) == 0 &&
                   Current->Path[OldLength] == '/') {
            size_t SuffixLength = strlen(Current->Path + OldLength);
            size_t NewLength = strlen(NewPath);
            char *Combined = (char *)Ext4Alloc(NewLength + SuffixLength + 1);
            if (Combined) {
                RtlCopyMemory(Combined, NewPath, NewLength);
                RtlCopyMemory(Combined + NewLength, Current->Path + OldLength,
                              SuffixLength + 1);
                Ext4Free(Current->Path);
                Current->Path = Combined;
            }
        }
    }

    Ext4Free(OldPath);
    (void)Ext4RefreshFcb(Vcb, Fcb);
    Ext4Free(NewPath);
    return STATUS_SUCCESS;
}

/* Hard link. Layout FILE_LINK_INFORMATION dan FILE_LINK_INFORMATION_EX sama
 * dengan rename (Flags, RootDirectory, FileNameLength, FileName). Jika
 * RootDirectory != NULL, FileName relatif terhadap direktori itu; jika NULL,
 * FileName adalah path absolut volume. */
static NTSTATUS Ext4SetLinkInformation(
    _In_ PEXT4_VCB Vcb, _Inout_ PEXT4_FCB Fcb, _In_ PVOID Buffer,
    _In_ ULONG Length
) {
    typedef struct _EXT4_LINK_INFO {
        ULONG Flags;
        HANDLE RootDirectory;
        ULONG FileNameLength;
        WCHAR FileName[1];
    } EXT4_LINK_INFO, *PEXT4_LINK_INFO;

    PEXT4_LINK_INFO Info = (PEXT4_LINK_INFO)Buffer;
    UNICODE_STRING NewName;
    char *Utf8 = NULL;
    char *NewPath = NULL;
    NTSTATUS Status;
    int Error;

    if (Vcb->ReadOnly) return STATUS_MEDIA_WRITE_PROTECTED;
    if (Length < (ULONG)FIELD_OFFSET(EXT4_LINK_INFO, FileName)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Info->FileNameLength == 0 || (Info->FileNameLength & 1) ||
        Info->FileNameLength > 65534) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Length < (ULONG)FIELD_OFFSET(EXT4_LINK_INFO, FileName) +
                 Info->FileNameLength) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!Fcb->Path || Fcb->IsDirectory) return STATUS_FILE_IS_A_DIRECTORY;

    NewName.Buffer = Info->FileName;
    NewName.Length = (USHORT)Info->FileNameLength;
    NewName.MaximumLength = (USHORT)Info->FileNameLength;

    Status = Ext4UnicodeToUtf8(&NewName, &Utf8);
    if (!NT_SUCCESS(Status)) return Status;

    if (Info->RootDirectory != NULL) {
        /* Win32 mengirim handle direktori + nama relatif untuk hardlink
         * relatif. Ambil FCB dari handle, pastikan volume sama, lalu susun
         * path absolut. Nama yang diawali separator tetap diperlakukan
         * sebagai path dari root volume. */
        PVOID Object = NULL;
        PFILE_OBJECT RootFileObject;
        PEXT4_FCB RootFcb;
        char *Combined;
        size_t RootLength;
        size_t NameLength;

        Status = ObReferenceObjectByHandle(Info->RootDirectory, 0,
                                           *IoFileObjectType, KernelMode,
                                           &Object, NULL);
        if (!NT_SUCCESS(Status)) {
            Ext4Free(Utf8);
            return Status;
        }
        RootFileObject = (PFILE_OBJECT)Object;
        if (RootFileObject->DeviceObject != Vcb->DeviceObject) {
            ObfDereferenceObject(RootFileObject);
            Ext4Free(Utf8);
            return STATUS_NOT_SAME_DEVICE;
        }
        RootFcb = (PEXT4_FCB)RootFileObject->FsContext;
        if (!RootFcb || RootFcb->Vcb != Vcb) {
            ObfDereferenceObject(RootFileObject);
            Ext4Free(Utf8);
            return STATUS_NOT_SAME_DEVICE;
        }
        if (RootFcb->DeletePending || RootFcb->Deleted) {
            ObfDereferenceObject(RootFileObject);
            Ext4Free(Utf8);
            return STATUS_DELETE_PENDING;
        }
        if (!RootFcb->IsDirectory || !RootFcb->Path) {
            ObfDereferenceObject(RootFileObject);
            Ext4Free(Utf8);
            return STATUS_NOT_A_DIRECTORY;
        }

        RootLength = strlen(RootFcb->Path);
        NameLength = strlen(Utf8);
        Combined = (char *)Ext4Alloc(RootLength + NameLength + 2);
        if (!Combined) {
            ObfDereferenceObject(RootFileObject);
            Ext4Free(Utf8);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        if (NameLength > 0 && (Utf8[0] == '/' || Utf8[0] == '\\')) {
            RtlCopyMemory(Combined, Utf8, NameLength + 1);
        } else {
            RtlCopyMemory(Combined, RootFcb->Path, RootLength);
            if (RootLength == 0 || Combined[RootLength - 1] != '/') {
                Combined[RootLength++] = '/';
            }
            RtlCopyMemory(Combined + RootLength, Utf8, NameLength + 1);
        }
        ObfDereferenceObject(RootFileObject);
        Ext4Free(Utf8);
        Utf8 = Combined;
    }

    Status = Ext4NormalizePath(Utf8, &NewPath);
    Ext4Free(Utf8);
    if (!NT_SUCCESS(Status)) return Status;

    Status = Ext4ResolvePathLinks(Vcb, &NewPath);
    if (!NT_SUCCESS(Status)) {
        Ext4Free(NewPath);
        return Status;
    }

    if (strcmp(NewPath, "/") == 0 || strcmp(NewPath, Fcb->Path) == 0) {
        Ext4Free(NewPath);
        return STATUS_OBJECT_NAME_COLLISION;
    }

    Error = ext4_link_path(&Vcb->Ext4Fs, Fcb->Path, NewPath);
    Ext4Free(NewPath);
    if (Error != EXT4_OK) return Ext4MapError(Error);

    (void)Ext4RefreshFcb(Vcb, Fcb);
    return STATUS_SUCCESS;
}

static NTSTATUS Ext4SetDisposition(
    _In_ PEXT4_VCB Vcb, _Inout_ PEXT4_FCB Fcb, _In_ BOOLEAN Delete,
    _In_ BOOLEAN IgnoreReadOnly
) {
    if (!Delete) {
        Fcb->DeletePending = FALSE;
        return STATUS_SUCCESS;
    }
    if (Vcb->ReadOnly) return STATUS_MEDIA_WRITE_PROTECTED;
    if (!IgnoreReadOnly && !Fcb->IsDirectory &&
        (Fcb->Inode.i_mode & 0222) == 0) {
        return STATUS_ACCESS_DENIED;
    }
    return Ext4SetDeletePendingLocked(Vcb, Fcb);
}

NTSTATUS Ext4SetInformation(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = Stack->FileObject;
    PEXT4_VCB Vcb = (PEXT4_VCB)DeviceObject->DeviceExtension;
    PEXT4_FCB Fcb = FileObject ? (PEXT4_FCB)FileObject->FsContext : NULL;
    PEXT4_CCB Ccb = FileObject ? (PEXT4_CCB)FileObject->FsContext2 : NULL;
    FILE_INFORMATION_CLASS InfoClass = Stack->Parameters.SetFile.FileInformationClass;
    ULONG Length = Stack->Parameters.SetFile.Length;
    PVOID Buffer = Irp->AssociatedIrp.SystemBuffer;
    NTSTATUS Status = STATUS_SUCCESS;
    int Error;

    if (!Fcb) return Ext4CompleteIrp(Irp, STATUS_INVALID_PARAMETER, 0);

    if (InfoClass == FilePositionInformation) {
        PFILE_POSITION_INFORMATION Info = (PFILE_POSITION_INFORMATION)Buffer;
        if (!Buffer || Length < sizeof(FILE_POSITION_INFORMATION)) {
            return Ext4CompleteIrp(Irp, STATUS_INVALID_PARAMETER, 0);
        }
        if (Fcb->IsDirectory && Info->CurrentByteOffset.QuadPart != 0) {
            return Ext4CompleteIrp(Irp, STATUS_INVALID_PARAMETER, 0);
        }
        FileObject->CurrentByteOffset = Info->CurrentByteOffset;
        return Ext4CompleteIrp(Irp, STATUS_SUCCESS, 0);
    }

    if (!Buffer) return Ext4CompleteIrp(Irp, STATUS_INVALID_PARAMETER, 0);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL && InfoClass != FileDispositionInformation &&
        InfoClass != FileDispositionInformationEx) {
        return Ext4CompleteIrp(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }

    ExAcquireResourceExclusiveLite(&Vcb->VcbResource, TRUE);
    Error = Ext4RefreshFcb(Vcb, Fcb);
    if (Error != EXT4_OK) {
        ExReleaseResourceLite(&Vcb->VcbResource);
        return Ext4CompleteIrp(Irp, Ext4MapError(Error), 0);
    }

    switch (InfoClass) {
    case FileBasicInformation:
        if (Length < sizeof(FILE_BASIC_INFORMATION)) Status = STATUS_BUFFER_TOO_SMALL;
        else Status = Ext4SetBasicInformation(Vcb, Fcb, (PFILE_BASIC_INFORMATION)Buffer);
        break;
    case FileEndOfFileInformation: {
        PFILE_END_OF_FILE_INFORMATION Info = (PFILE_END_OF_FILE_INFORMATION)Buffer;
        if (Length < sizeof(FILE_END_OF_FILE_INFORMATION)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        if (Fcb->IsDirectory) { Status = STATUS_INVALID_PARAMETER; break; }
        if (Info->EndOfFile.QuadPart < 0) { Status = STATUS_INVALID_PARAMETER; break; }
        if (Ext4InodeIsSymlink(&Fcb->Inode)) { Status = STATUS_ACCESS_DENIED; break; }
        if (Vcb->ReadOnly) { Status = STATUS_MEDIA_WRITE_PROTECTED; break; }
        Error = ext4_truncate(&Vcb->Ext4Fs, Fcb->InodeNo,
                              (uint64_t)Info->EndOfFile.QuadPart);
        if (Error != EXT4_OK) Status = Ext4MapError(Error);
        else (void)Ext4RefreshFcb(Vcb, Fcb);
        break;
    }
    case FileAllocationInformation: {
        PFILE_ALLOCATION_INFORMATION Info = (PFILE_ALLOCATION_INFORMATION)Buffer;
        if (Length < sizeof(FILE_ALLOCATION_INFORMATION)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        if (Info->AllocationSize.QuadPart < 0) { Status = STATUS_INVALID_PARAMETER; break; }
        if (Vcb->ReadOnly) { Status = STATUS_MEDIA_WRITE_PROTECTED; break; }
        /* ext4 tidak punya preallocasi; EOF tidak boleh berubah. */
        Status = STATUS_SUCCESS;
        break;
    }
    case FileValidDataLengthInformation: {
        PFILE_VALID_DATA_LENGTH_INFORMATION Info = (PFILE_VALID_DATA_LENGTH_INFORMATION)Buffer;
        if (Length < sizeof(FILE_VALID_DATA_LENGTH_INFORMATION)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        if (Info->ValidDataLength.QuadPart < 0 ||
            Info->ValidDataLength.QuadPart > Fcb->Header.FileSize.QuadPart) {
            Status = STATUS_INVALID_PARAMETER;
            break;
        }
        Fcb->Header.ValidDataLength = Info->ValidDataLength;
        Status = STATUS_SUCCESS;
        break;
    }
    case FileDispositionInformation: {
        typedef struct _EXT4_DISPOSITION_INFO { BOOLEAN DeleteFile; } EXT4_DISPOSITION_INFO;
        EXT4_DISPOSITION_INFO *Info = (EXT4_DISPOSITION_INFO *)Buffer;
        if (Length < sizeof(EXT4_DISPOSITION_INFO)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        Status = Ext4SetDisposition(Vcb, Fcb, Info->DeleteFile, FALSE);
        if (NT_SUCCESS(Status) && Ccb) Ccb->DeleteOnClose = Info->DeleteFile;
        break;
    }
    case FileDispositionInformationEx: {
        typedef struct _EXT4_DISPOSITION_EX { ULONG Flags; } EXT4_DISPOSITION_EX;
        EXT4_DISPOSITION_EX *Info = (EXT4_DISPOSITION_EX *)Buffer;
        BOOLEAN Delete;
        BOOLEAN IgnoreReadOnly;
        if (Length < sizeof(EXT4_DISPOSITION_EX)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        Delete = BooleanFlagOn(Info->Flags, FILE_DISPOSITION_FLAG_DELETE);
        IgnoreReadOnly = BooleanFlagOn(Info->Flags,
                                       FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE);
        Status = Ext4SetDisposition(Vcb, Fcb, Delete, IgnoreReadOnly);
        if (NT_SUCCESS(Status) && Ccb) Ccb->DeleteOnClose = Delete;
        break;
    }
    case FileRenameInformation:
    case FileRenameInformationEx:
        Status = Ext4SetRenameInformation(Vcb, Fcb, Buffer, Length,
                                          InfoClass == FileRenameInformationEx);
        break;
    case FileLinkInformation:
    case FileLinkInformationEx:
        Status = Ext4SetLinkInformation(Vcb, Fcb, Buffer, Length);
        break;
    case FileShortNameInformation:
        Status = STATUS_NOT_SUPPORTED;
        break;
    default:
        Status = STATUS_INVALID_INFO_CLASS;
        break;
    }

    ExReleaseResourceLite(&Vcb->VcbResource);
    return Ext4CompleteIrp(Irp, Status, 0);
}

/* ------------------------------------------------------ directory control */

typedef enum _EXT4_DIR_KIND {
    Ext4DirKindUnknown = 0,
    Ext4DirKindDirectory,
    Ext4DirKindFull,
    Ext4DirKindBoth,
    Ext4DirKindIdFull,
    Ext4DirKindIdBoth,
    Ext4DirKindNames,
    Ext4DirKindIdExtd,
    Ext4DirKindIdExtdBoth,
    Ext4DirKindId64Extd,
    Ext4DirKindId64ExtdBoth,
    Ext4DirKindIdAllExtd,
    Ext4DirKindIdAllExtdBoth
} EXT4_DIR_KIND;

typedef struct _EXT4_DIR_COMMON {
    ULONG NextEntryOffset;
    ULONG FileIndex;
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER EndOfFile;
    LARGE_INTEGER AllocationSize;
    ULONG FileAttributes;
    ULONG FileNameLength;
} EXT4_DIR_COMMON, *PEXT4_DIR_COMMON;

typedef struct _EXT4_DIR_ENUM {
    PUCHAR Buffer;
    ULONG Length;
    ULONG Used;
    ULONG StartIndex;
    ULONG CurrentIndex;
    ULONG Emitted;
    ULONG LastEntryOffset;
    BOOLEAN SingleEntry;
    BOOLEAN HasLastEntry;
    FILE_INFORMATION_CLASS InfoClass;
    EXT4_DIR_KIND Kind;
    ULONG NameOffset;
    PEXT4_VCB Vcb;
    PUNICODE_STRING Pattern;
    NTSTATUS Status;
} EXT4_DIR_ENUM, *PEXT4_DIR_ENUM;

static ULONG Ext4DirNameOffset(_In_ FILE_INFORMATION_CLASS InfoClass,
                               _Out_ EXT4_DIR_KIND *Kind) {
    *Kind = Ext4DirKindUnknown;
    switch (InfoClass) {
    case FileDirectoryInformation:
        *Kind = Ext4DirKindDirectory;
        return FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileName);
    case FileFullDirectoryInformation:
        *Kind = Ext4DirKindFull;
        return FIELD_OFFSET(FILE_FULL_DIR_INFORMATION, FileName);
    case FileBothDirectoryInformation:
        *Kind = Ext4DirKindBoth;
        return FIELD_OFFSET(FILE_BOTH_DIR_INFORMATION, FileName);
    case FileIdFullDirectoryInformation:
        *Kind = Ext4DirKindIdFull;
        return FIELD_OFFSET(FILE_ID_FULL_DIR_INFORMATION, FileName);
    case FileIdBothDirectoryInformation:
        *Kind = Ext4DirKindIdBoth;
        return FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileName);
    case FileNamesInformation:
        *Kind = Ext4DirKindNames;
        return FIELD_OFFSET(FILE_NAMES_INFORMATION, FileName);
    case FileIdExtdDirectoryInformation:
        *Kind = Ext4DirKindIdExtd;
        return FIELD_OFFSET(FILE_ID_EXTD_DIR_INFORMATION, FileName);
    case FileIdExtdBothDirectoryInformation:
        *Kind = Ext4DirKindIdExtdBoth;
        return FIELD_OFFSET(FILE_ID_EXTD_BOTH_DIR_INFORMATION, FileName);
    case FileId64ExtdDirectoryInformation:
        *Kind = Ext4DirKindId64Extd;
        return FIELD_OFFSET(FILE_ID_64_EXTD_DIR_INFORMATION, FileName);
    case FileId64ExtdBothDirectoryInformation:
        *Kind = Ext4DirKindId64ExtdBoth;
        return FIELD_OFFSET(FILE_ID_64_EXTD_BOTH_DIR_INFORMATION, FileName);
    case FileIdAllExtdDirectoryInformation:
        *Kind = Ext4DirKindIdAllExtd;
        return FIELD_OFFSET(FILE_ID_ALL_EXTD_DIR_INFORMATION, FileName);
    case FileIdAllExtdBothDirectoryInformation:
        *Kind = Ext4DirKindIdAllExtdBoth;
        return FIELD_OFFSET(FILE_ID_ALL_EXTD_BOTH_DIR_INFORMATION, FileName);
    default:
        return 0;
    }
}

static int Ext4DirEnumCallback(void *Context, uint32_t InodeNo, uint8_t FileType,
                               const char *Name, uint8_t NameLength) {
    PEXT4_DIR_ENUM Enum = (PEXT4_DIR_ENUM)Context;
    ext4_inode_t Inode;
    WCHAR NameBuffer[256];
    ULONG NameBytes = 0;
    UNICODE_STRING UnicodeName;
    ULONG EntrySize;
    ULONG Index;
    PUCHAR Entry;
    PEXT4_DIR_COMMON Common;
    uint64_t FileSize;
    uint64_t Allocation;
    ULONG Attributes;
    BOOLEAN IsSymlink;

    UNREFERENCED_PARAMETER(FileType);

    if ((NameLength == 1 && Name[0] == '.') ||
        (NameLength == 2 && Name[0] == '.' && Name[1] == '.')) {
        return 0;
    }

    Index = Enum->CurrentIndex++;

    if (!NT_SUCCESS(Ext4Utf8ToUnicode(Name, NameLength, NameBuffer,
                                      sizeof(NameBuffer) - sizeof(WCHAR),
                                      &NameBytes))) {
        return 0;
    }
    UnicodeName.Buffer = NameBuffer;
    UnicodeName.Length = (USHORT)NameBytes;
    UnicodeName.MaximumLength = (USHORT)sizeof(NameBuffer);

    if (Enum->Pattern && Enum->Pattern->Length > 0) {
        if (!FsRtlIsNameInExpression(Enum->Pattern, &UnicodeName, FALSE, NULL)) {
            return 0;
        }
    }

    if (Index < Enum->StartIndex) return 0;

    if (ext4_read_inode(&Enum->Vcb->Ext4Fs, InodeNo, &Inode) != EXT4_OK) {
        Enum->Status = STATUS_FILE_CORRUPT_ERROR;
        return 1;
    }
    IsSymlink = Ext4InodeIsSymlink(&Inode);

    EntrySize = Enum->NameOffset + NameBytes;
    EntrySize = (EntrySize + 7) & ~7UL;
    if (Enum->Used + EntrySize > Enum->Length) {
        /* Jangan majukan offset: entri ini harus dicoba lagi dengan buffer
         * yang lebih besar pada panggilan berikutnya. */
        Enum->CurrentIndex = Index;
        Enum->Status = (Enum->Emitted == 0) ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
        return 1;
    }

    Entry = Enum->Buffer + Enum->Used;
    RtlZeroMemory(Entry, EntrySize);

    if (Enum->Kind == Ext4DirKindNames) {
        PFILE_NAMES_INFORMATION Info = (PFILE_NAMES_INFORMATION)Entry;
        Info->FileIndex = Index + 1;
        Info->FileNameLength = NameBytes;
    } else {
        Common = (PEXT4_DIR_COMMON)Entry;
        Common->FileIndex = Index + 1;
        Ext4UnixToTime(Inode.i_crtime ? Inode.i_crtime : Inode.i_ctime, &Common->CreationTime);
        Ext4UnixToTime(Inode.i_atime, &Common->LastAccessTime);
        Ext4UnixToTime(Inode.i_mtime, &Common->LastWriteTime);
        Ext4UnixToTime(Inode.i_ctime, &Common->ChangeTime);
        FileSize = Ext4InodeSize(&Inode);
        if ((Inode.i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR) FileSize = 0;
        Allocation = Ext4AllocationSize(&Enum->Vcb->Ext4Fs, &Inode);
        Common->EndOfFile.QuadPart = (LONGLONG)FileSize;
        Common->AllocationSize.QuadPart = (LONGLONG)Allocation;
        Attributes = Ext4FileAttributes(&Inode);
        Common->FileAttributes = Attributes;
        Common->FileNameLength = NameBytes;

        switch (Enum->Kind) {
        case Ext4DirKindFull:
            ((PFILE_FULL_DIR_INFORMATION)Entry)->EaSize = 0;
            break;
        case Ext4DirKindBoth:
            ((PFILE_BOTH_DIR_INFORMATION)Entry)->EaSize = 0;
            ((PFILE_BOTH_DIR_INFORMATION)Entry)->ShortNameLength = 0;
            break;
        case Ext4DirKindIdFull:
            ((PFILE_ID_FULL_DIR_INFORMATION)Entry)->EaSize = 0;
            ((PFILE_ID_FULL_DIR_INFORMATION)Entry)->FileId.QuadPart = InodeNo;
            break;
        case Ext4DirKindIdBoth:
            ((PFILE_ID_BOTH_DIR_INFORMATION)Entry)->EaSize = 0;
            ((PFILE_ID_BOTH_DIR_INFORMATION)Entry)->ShortNameLength = 0;
            ((PFILE_ID_BOTH_DIR_INFORMATION)Entry)->FileId.QuadPart = InodeNo;
            break;
        case Ext4DirKindIdExtd: {
            PFILE_ID_EXTD_DIR_INFORMATION Info = (PFILE_ID_EXTD_DIR_INFORMATION)Entry;
            uint64_t Id = InodeNo;
            Info->EaSize = 0;
            Info->ReparsePointTag = IsSymlink ? IO_REPARSE_TAG_SYMLINK : 0;
            RtlCopyMemory(Info->FileId.Identifier, &Id, sizeof(Id));
            break;
        }
        case Ext4DirKindIdExtdBoth: {
            PFILE_ID_EXTD_BOTH_DIR_INFORMATION Info = (PFILE_ID_EXTD_BOTH_DIR_INFORMATION)Entry;
            uint64_t Id = InodeNo;
            Info->EaSize = 0;
            Info->ReparsePointTag = IsSymlink ? IO_REPARSE_TAG_SYMLINK : 0;
            RtlCopyMemory(Info->FileId.Identifier, &Id, sizeof(Id));
            Info->ShortNameLength = 0;
            break;
        }
        case Ext4DirKindId64Extd: {
            PFILE_ID_64_EXTD_DIR_INFORMATION Info = (PFILE_ID_64_EXTD_DIR_INFORMATION)Entry;
            Info->EaSize = 0;
            Info->ReparsePointTag = IsSymlink ? IO_REPARSE_TAG_SYMLINK : 0;
            Info->FileId.QuadPart = InodeNo;
            break;
        }
        case Ext4DirKindId64ExtdBoth: {
            PFILE_ID_64_EXTD_BOTH_DIR_INFORMATION Info = (PFILE_ID_64_EXTD_BOTH_DIR_INFORMATION)Entry;
            Info->EaSize = 0;
            Info->ReparsePointTag = IsSymlink ? IO_REPARSE_TAG_SYMLINK : 0;
            Info->FileId.QuadPart = InodeNo;
            Info->ShortNameLength = 0;
            break;
        }
        case Ext4DirKindIdAllExtd: {
            PFILE_ID_ALL_EXTD_DIR_INFORMATION Info = (PFILE_ID_ALL_EXTD_DIR_INFORMATION)Entry;
            uint64_t Id = InodeNo;
            Info->EaSize = 0;
            Info->ReparsePointTag = IsSymlink ? IO_REPARSE_TAG_SYMLINK : 0;
            Info->FileId.QuadPart = InodeNo;
            RtlZeroMemory(Info->FileId128.Identifier, sizeof(Info->FileId128.Identifier));
            RtlCopyMemory(Info->FileId128.Identifier, &Id, sizeof(Id));
            break;
        }
        case Ext4DirKindIdAllExtdBoth: {
            PFILE_ID_ALL_EXTD_BOTH_DIR_INFORMATION Info = (PFILE_ID_ALL_EXTD_BOTH_DIR_INFORMATION)Entry;
            uint64_t Id = InodeNo;
            Info->EaSize = 0;
            Info->ReparsePointTag = IsSymlink ? IO_REPARSE_TAG_SYMLINK : 0;
            Info->FileId.QuadPart = InodeNo;
            RtlZeroMemory(Info->FileId128.Identifier, sizeof(Info->FileId128.Identifier));
            RtlCopyMemory(Info->FileId128.Identifier, &Id, sizeof(Id));
            Info->ShortNameLength = 0;
            break;
        }
        default:
            break;
        }
    }

    RtlCopyMemory(Entry + Enum->NameOffset, NameBuffer, NameBytes);

    if (Enum->HasLastEntry) {
        *(PULONG)(Enum->Buffer + Enum->LastEntryOffset) =
            Enum->Used - Enum->LastEntryOffset;
    }
    Enum->LastEntryOffset = Enum->Used;
    Enum->HasLastEntry = TRUE;
    Enum->Used += EntrySize;
    Enum->Emitted++;

    if (Enum->SingleEntry) {
        Enum->Status = STATUS_SUCCESS;
        return 1;
    }
    return 0;
}

NTSTATUS Ext4DirectoryControl(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = Stack->FileObject;
    PEXT4_VCB Vcb = (PEXT4_VCB)DeviceObject->DeviceExtension;
    PEXT4_FCB Fcb = FileObject ? (PEXT4_FCB)FileObject->FsContext : NULL;
    PEXT4_CCB Ccb = FileObject ? (PEXT4_CCB)FileObject->FsContext2 : NULL;
    PVOID Buffer;
    ULONG Length;
    FILE_INFORMATION_CLASS InfoClass;
    EXT4_DIR_KIND Kind;
    ULONG NameOffset;
    BOOLEAN Restart;
    BOOLEAN Single;
    EXT4_DIR_ENUM Enum;
    int Error;
    NTSTATUS Status;

    if (Stack->MinorFunction != IRP_MN_QUERY_DIRECTORY) {
        return Ext4CompleteIrp(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
    if (!Fcb || !Fcb->IsDirectory || !Ccb) {
        return Ext4CompleteIrp(Irp, STATUS_INVALID_PARAMETER, 0);
    }

    Length = Stack->Parameters.QueryDirectory.Length;
    InfoClass = Stack->Parameters.QueryDirectory.FileInformationClass;
    NameOffset = Ext4DirNameOffset(InfoClass, &Kind);
    if (NameOffset == 0) return Ext4CompleteIrp(Irp, STATUS_INVALID_INFO_CLASS, 0);

    Buffer = Ext4GetIrpBuffer(Irp);
    if (!Buffer) Buffer = Irp->AssociatedIrp.SystemBuffer;
    if (!Buffer || Length < sizeof(ULONG)) {
        return Ext4CompleteIrp(Irp, STATUS_INVALID_USER_BUFFER, 0);
    }

    Restart = BooleanFlagOn(Stack->Flags, SL_RESTART_SCAN);
    Single = BooleanFlagOn(Stack->Flags, SL_RETURN_SINGLE_ENTRY);
    {
        BOOLEAN FirstScan = Restart || (Ccb->DirectoryOffset == 0);

        ExAcquireResourceExclusiveLite(&Vcb->VcbResource, TRUE);
        Error = Ext4RefreshFcb(Vcb, Fcb);
        if (Error != EXT4_OK) {
            ExReleaseResourceLite(&Vcb->VcbResource);
            return Ext4CompleteIrp(Irp, Ext4MapError(Error), 0);
        }

        if (Restart) Ccb->DirectoryOffset = 0;

        RtlZeroMemory(&Enum, sizeof(Enum));
        Enum.Buffer = (PUCHAR)Buffer;
        Enum.Length = Length;
        Enum.StartIndex = Ccb->DirectoryOffset;
        Enum.CurrentIndex = 0;
        Enum.SingleEntry = Single;
        Enum.InfoClass = InfoClass;
        Enum.Kind = Kind;
        Enum.NameOffset = NameOffset;
        Enum.Vcb = Vcb;
        Enum.Pattern = Stack->Parameters.QueryDirectory.FileName;
        Enum.Status = STATUS_SUCCESS;

        Error = ext4_dir_iterate(&Vcb->Ext4Fs, &Fcb->Inode, Ext4DirEnumCallback, &Enum);
        Ccb->DirectoryOffset = Enum.CurrentIndex;
        ExReleaseResourceLite(&Vcb->VcbResource);

        if (Error != EXT4_OK && Enum.Used == 0) {
            return Ext4CompleteIrp(Irp, Ext4MapError(Error), 0);
        }
        if (Enum.Used == 0) {
            Status = FirstScan ? STATUS_NO_SUCH_FILE : STATUS_NO_MORE_FILES;
            if (Enum.Status == STATUS_FILE_CORRUPT_ERROR) Status = Enum.Status;
            return Ext4CompleteIrp(Irp, Status, 0);
        }
        if (!NT_SUCCESS(Enum.Status)) {
            return Ext4CompleteIrp(Irp, Enum.Status, (Enum.Emitted == 0) ? 0 : Enum.Used);
        }

        return Ext4CompleteIrp(Irp, STATUS_SUCCESS, Enum.Used);
    }
}

/* --------------------------------------------------------- volume info */

static uint32_t Ext4VolumeSerial(const ext4_fs_t *Fs) {
    return ((uint32_t)Fs->sb.s_uuid[0] << 24) |
           ((uint32_t)Fs->sb.s_uuid[1] << 16) |
           ((uint32_t)Fs->sb.s_uuid[2] << 8) |
           (uint32_t)Fs->sb.s_uuid[3];
}

NTSTATUS Ext4QueryVolumeInformation(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PEXT4_VCB Vcb = (PEXT4_VCB)DeviceObject->DeviceExtension;
    FS_INFORMATION_CLASS InfoClass = Stack->Parameters.QueryVolume.FsInformationClass;
    ULONG Length = Stack->Parameters.QueryVolume.Length;
    PVOID Buffer = Irp->AssociatedIrp.SystemBuffer;
    ext4_fs_t *Fs = &Vcb->Ext4Fs;
    uint64_t Total = Ext4TotalBlocks(Fs);
    uint64_t Free = Ext4FreeBlocks(Fs);
    ULONG BlockSize = Fs->block_size ? Fs->block_size : 1024;
    ULONG SectorsPerUnit = BlockSize / 512;
    NTSTATUS Status = STATUS_SUCCESS;
    ULONG BytesWritten = 0;

    if (!Buffer) return Ext4CompleteIrp(Irp, STATUS_INVALID_PARAMETER, 0);
    if (SectorsPerUnit == 0) SectorsPerUnit = 1;

    switch (InfoClass) {
    case FileFsVolumeInformation: {
        PFILE_FS_VOLUME_INFORMATION Info = (PFILE_FS_VOLUME_INFORMATION)Buffer;
        ULONG LabelChars = 0;
        WCHAR Label[64];
        ULONG LabelBytes = 0;
        ULONG Required;
        if (Length < (ULONG)FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        RtlZeroMemory(Label, sizeof(Label));
        (void)Ext4Utf8ToUnicode(Fs->sb.s_volume_name, 16, Label,
                                sizeof(Label), &LabelBytes);
        LabelChars = LabelBytes / sizeof(WCHAR);
        while (LabelChars > 0 && Label[LabelChars - 1] == L'\0') LabelChars--;
        Required = FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel) +
                   LabelChars * sizeof(WCHAR);
        if (Length < Required) {
            Status = STATUS_BUFFER_OVERFLOW;
            BytesWritten = Required;
            break;
        }
        Info->VolumeCreationTime.QuadPart = 0;
        Ext4UnixToTime(Fs->sb.s_mkfs_time ? Fs->sb.s_mkfs_time : Fs->sb.s_wtime,
                       &Info->VolumeCreationTime);
        Info->VolumeSerialNumber = Ext4VolumeSerial(Fs);
        Info->VolumeLabelLength = LabelChars * sizeof(WCHAR);
        Info->SupportsObjects = FALSE;
        RtlCopyMemory(Info->VolumeLabel, Label, Info->VolumeLabelLength);
        BytesWritten = Required;
        break;
    }
    case FileFsSizeInformation: {
        PFILE_FS_SIZE_INFORMATION Info;
        if (Length < sizeof(FILE_FS_SIZE_INFORMATION)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        Info = (PFILE_FS_SIZE_INFORMATION)Buffer;
        Info->TotalAllocationUnits.QuadPart = (LONGLONG)(Total - Fs->sb.s_first_data_block);
        Info->AvailableAllocationUnits.QuadPart = (LONGLONG)Free;
        Info->SectorsPerAllocationUnit = SectorsPerUnit;
        Info->BytesPerSector = 512;
        BytesWritten = sizeof(FILE_FS_SIZE_INFORMATION);
        break;
    }
    case FileFsFullSizeInformation: {
        PFILE_FS_FULL_SIZE_INFORMATION Info;
        if (Length < sizeof(FILE_FS_FULL_SIZE_INFORMATION)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        Info = (PFILE_FS_FULL_SIZE_INFORMATION)Buffer;
        Info->TotalAllocationUnits.QuadPart = (LONGLONG)(Total - Fs->sb.s_first_data_block);
        Info->CallerAvailableAllocationUnits.QuadPart = (LONGLONG)Free;
        Info->ActualAvailableAllocationUnits.QuadPart = (LONGLONG)Free;
        Info->SectorsPerAllocationUnit = SectorsPerUnit;
        Info->BytesPerSector = 512;
        BytesWritten = sizeof(FILE_FS_FULL_SIZE_INFORMATION);
        break;
    }
    case FileFsDeviceInformation: {
        PFILE_FS_DEVICE_INFORMATION Info;
        if (Length < sizeof(FILE_FS_DEVICE_INFORMATION)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        Info = (PFILE_FS_DEVICE_INFORMATION)Buffer;
        Info->DeviceType = FILE_DEVICE_DISK;
        Info->Characteristics = FILE_DEVICE_IS_MOUNTED;
        if (Vcb->ReadOnly) Info->Characteristics |= FILE_READ_ONLY_DEVICE;
        BytesWritten = sizeof(FILE_FS_DEVICE_INFORMATION);
        break;
    }
    case FileFsAttributeInformation: {
        PFILE_FS_ATTRIBUTE_INFORMATION Info;
        ULONG Required = FIELD_OFFSET(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName) +
                         (4 * sizeof(WCHAR));
        if (Length < Required) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        Info = (PFILE_FS_ATTRIBUTE_INFORMATION)Buffer;
        Info->FileSystemAttributes = FILE_UNICODE_ON_DISK |
                                     FILE_CASE_SENSITIVE_SEARCH |
                                     FILE_CASE_PRESERVED_NAMES |
                                     FILE_SUPPORTS_SPARSE_FILES |
                                     FILE_SUPPORTS_REPARSE_POINTS;
        if (Vcb->ReadOnly) Info->FileSystemAttributes |= FILE_READ_ONLY_VOLUME;
        Info->MaximumComponentNameLength = EXT4_MAX_COMPONENT;
        Info->FileSystemNameLength = 4 * sizeof(WCHAR);
        Info->FileSystemName[0] = L'E';
        Info->FileSystemName[1] = L'X';
        Info->FileSystemName[2] = L'T';
        Info->FileSystemName[3] = L'4';
        BytesWritten = Required;
        break;
    }
    case FileFsSectorSizeInformation: {
        PFILE_FS_SECTOR_SIZE_INFORMATION Info;
        ULONG Sector = Vcb->SectorSize ? Vcb->SectorSize : 512;
        if (Length < sizeof(FILE_FS_SECTOR_SIZE_INFORMATION)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        Info = (PFILE_FS_SECTOR_SIZE_INFORMATION)Buffer;
        Info->LogicalBytesPerSector = Sector;
        Info->PhysicalBytesPerSectorForAtomicity = Sector;
        Info->PhysicalBytesPerSectorForPerformance = Sector;
        Info->FileSystemEffectivePhysicalBytesPerSectorForAtomicity = Sector;
        Info->Flags = SSINFO_FLAGS_ALIGNED_DEVICE |
                      SSINFO_FLAGS_PARTITION_ALIGNED_ON_DEVICE;
        Info->ByteOffsetForSectorAlignment = 0;
        Info->ByteOffsetForPartitionAlignment = 0;
        BytesWritten = sizeof(FILE_FS_SECTOR_SIZE_INFORMATION);
        break;
    }
    case FileFsObjectIdInformation: {
        PFILE_FS_OBJECTID_INFORMATION Info;
        if (Length < sizeof(FILE_FS_OBJECTID_INFORMATION)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        Info = (PFILE_FS_OBJECTID_INFORMATION)Buffer;
        RtlCopyMemory(Info->ObjectId, Fs->sb.s_uuid, 16);
        RtlZeroMemory(Info->ExtendedInfo, sizeof(Info->ExtendedInfo));
        BytesWritten = sizeof(FILE_FS_OBJECTID_INFORMATION);
        break;
    }
    case FileFsVolumeFlagsInformation: {
        PFILE_FS_VOLUME_FLAGS_INFORMATION Info;
        if (Length < sizeof(FILE_FS_VOLUME_FLAGS_INFORMATION)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        Info = (PFILE_FS_VOLUME_FLAGS_INFORMATION)Buffer;
        Info->Flags = 0;
        BytesWritten = sizeof(FILE_FS_VOLUME_FLAGS_INFORMATION);
        break;
    }
    default:
        Status = STATUS_INVALID_INFO_CLASS;
        break;
    }

    return Ext4CompleteIrp(Irp, Status, BytesWritten);
}

NTSTATUS Ext4SetVolumeInformation(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PEXT4_VCB Vcb = (PEXT4_VCB)DeviceObject->DeviceExtension;
    FS_INFORMATION_CLASS InfoClass = Stack->Parameters.SetVolume.FsInformationClass;
    ULONG Length = Stack->Parameters.SetVolume.Length;
    PVOID Buffer = Irp->AssociatedIrp.SystemBuffer;
    NTSTATUS Status = STATUS_SUCCESS;

    if (!Buffer) return Ext4CompleteIrp(Irp, STATUS_INVALID_PARAMETER, 0);
    if (Vcb->ReadOnly) return Ext4CompleteIrp(Irp, STATUS_MEDIA_WRITE_PROTECTED, 0);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return Ext4CompleteIrp(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }

    switch (InfoClass) {
    case FileFsLabelInformation: {
        PFILE_FS_LABEL_INFORMATION Info = (PFILE_FS_LABEL_INFORMATION)Buffer;
        UNICODE_STRING Label;
        char Utf8[64];
        ULONG Written = 0;
        if (Length < sizeof(FILE_FS_LABEL_INFORMATION) ||
            Info->VolumeLabelLength > 32 ||
            Length < FIELD_OFFSET(FILE_FS_LABEL_INFORMATION, VolumeLabel) +
                     Info->VolumeLabelLength) {
            Status = STATUS_INVALID_PARAMETER;
            break;
        }
        Label.Buffer = Info->VolumeLabel;
        Label.Length = (USHORT)Info->VolumeLabelLength;
        Label.MaximumLength = (USHORT)Info->VolumeLabelLength;
        RtlZeroMemory(Utf8, sizeof(Utf8));
        if (Label.Length > 0) {
            Status = RtlUnicodeToUTF8N(Utf8, sizeof(Utf8) - 1, &Written,
                                       Label.Buffer, Label.Length);
            if (Status != STATUS_SUCCESS) {
                Status = STATUS_INVALID_PARAMETER;
                break;
            }
        }
        ExAcquireResourceExclusiveLite(&Vcb->VcbResource, TRUE);
        RtlZeroMemory(Vcb->Ext4Fs.sb.s_volume_name,
                      sizeof(Vcb->Ext4Fs.sb.s_volume_name));
        RtlZeroMemory(Vcb->Ext4Fs.sb_raw + offsetof(ext4_super_block_t, s_volume_name),
                      sizeof(Vcb->Ext4Fs.sb.s_volume_name));
        RtlCopyMemory(Vcb->Ext4Fs.sb.s_volume_name, Utf8,
                      min(Written, sizeof(Vcb->Ext4Fs.sb.s_volume_name)));
        RtlCopyMemory(Vcb->Ext4Fs.sb_raw + offsetof(ext4_super_block_t, s_volume_name),
                      Utf8, min(Written, sizeof(Vcb->Ext4Fs.sb.s_volume_name)));
        Vcb->Ext4Fs.sb_dirty = true;
        {
            int Error = ext4_commit(&Vcb->Ext4Fs);
            Status = Ext4MapError(Error);
        }
        ExReleaseResourceLite(&Vcb->VcbResource);
        break;
    }
    default:
        Status = STATUS_INVALID_INFO_CLASS;
        break;
    }

    return Ext4CompleteIrp(Irp, Status, 0);
}

/* -------------------------------------------------------- flush/shutdown */

NTSTATUS Ext4FlushBuffers(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PEXT4_VCB Vcb = (PEXT4_VCB)DeviceObject->DeviceExtension;
    NTSTATUS Status = STATUS_SUCCESS;

    if (Vcb && Vcb->Ext4Fs.writable) {
        if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
            return Ext4CompleteIrp(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
        }
        ExAcquireResourceExclusiveLite(&Vcb->VcbResource, TRUE);
        Status = Ext4MapError(ext4_flush(&Vcb->Ext4Fs));
        ExReleaseResourceLite(&Vcb->VcbResource);
    }
    return Ext4CompleteIrp(Irp, Status, 0);
}

NTSTATUS Ext4Shutdown(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PEXT4_VCB Vcb = (PEXT4_VCB)DeviceObject->DeviceExtension;
    NTSTATUS Status = STATUS_SUCCESS;

    if (Vcb && Vcb->Ext4Fs.writable && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        ExAcquireResourceExclusiveLite(&Vcb->VcbResource, TRUE);
        int Error = ext4_commit(&Vcb->Ext4Fs);
        if (Error == EXT4_OK) {
            uint16_t State = (Vcb->WriteError ||
                              Vcb->Ext4Fs.write_error != EXT4_OK)
                                 ? EXT4_ERROR_FS
                                 : EXT4_VALID_FS;
            Error = ext4_set_state(&Vcb->Ext4Fs, State);
        }
        Status = Ext4MapError(Error);
        ExReleaseResourceLite(&Vcb->VcbResource);
    }
    return Ext4CompleteIrp(Irp, Status, 0);
}

/* --------------------------------------------------------------- mount */

static NTSTATUS Ext4GetSectorSize(_In_ PDEVICE_OBJECT Target, _Out_ PULONG SectorSize) {
    DISK_GEOMETRY_EX Geometry;
    KEVENT Event;
    IO_STATUS_BLOCK IoStatus;
    PIRP Irp;
    NTSTATUS Status;

    *SectorSize = 512;
    if (!Target) return STATUS_INVALID_PARAMETER;

    KeInitializeEvent(&Event, NotificationEvent, FALSE);
    RtlZeroMemory(&Geometry, sizeof(Geometry));
    Irp = IoBuildDeviceIoControlRequest(
        IOCTL_DISK_GET_DRIVE_GEOMETRY_EX,
        Target,
        NULL, 0,
        &Geometry, sizeof(Geometry),
        FALSE,
        &Event,
        &IoStatus);
    if (!Irp) return STATUS_INSUFFICIENT_RESOURCES;

    Status = IoCallDriver(Target, Irp);
    if (Status == STATUS_PENDING) {
        KeWaitForSingleObject(&Event, Executive, KernelMode, FALSE, NULL);
        Status = IoStatus.Status;
    }
    if (NT_SUCCESS(Status) && IoStatus.Information >= sizeof(DISK_GEOMETRY)) {
        ULONG Value = Geometry.Geometry.BytesPerSector;
        if (Value >= 512 && (Value & (Value - 1)) == 0) {
            *SectorSize = Value;
        }
    }
    return STATUS_SUCCESS;
}

static VOID Ext4UnmountVcb(_In_ PEXT4_VCB Vcb) {
    if (!Vcb) return;
    if (Vcb->Ext4Fs.dev) {
        /* ext4_unmount() melakukan commit terakhir lalu menulis VALID_FS
         * atau ERROR_FS sesuai fs->write_error. */
        ext4_unmount(&Vcb->Ext4Fs);
    }
    if (Vcb->Vpb) {
        Vcb->Vpb->Flags &= ~VPB_MOUNTED;
        if (Vcb->Vpb->DeviceObject == Vcb->DeviceObject) {
            Vcb->Vpb->DeviceObject = NULL;
        }
    }
    Vcb->Magic = 0;
    ExDeleteResourceLite(&Vcb->VcbResource);
}

static NTSTATUS Ext4MountVolumeInternal(_In_ PDEVICE_OBJECT ControlDevice,
                                        _In_ PIRP Irp) {
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PVPB Vpb = Stack->Parameters.MountVolume.Vpb;
    PDEVICE_OBJECT Target = Stack->Parameters.MountVolume.DeviceObject;
    PEXT4_VCB Vcb = NULL;
    PDEVICE_OBJECT VolumeDevice = NULL;
    EXT4_WRITE_POLICY Policy;
    BOOLEAN AllowWrite;
    NTSTATUS Status;
    int Error;

    if (!Target || !Vpb) return STATUS_INVALID_PARAMETER;
    if (Vpb->Flags & VPB_MOUNTED) return STATUS_UNRECOGNIZED_VOLUME;

    Ext4ReadWritePolicy(&Ext4RegistryPath, &Policy);
    AllowWrite = Policy.Allow && Policy.UuidChars != 0;

    Status = IoCreateDevice(
        ControlDevice->DriverObject,
        sizeof(EXT4_VCB),
        NULL,
        FILE_DEVICE_DISK_FILE_SYSTEM,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &VolumeDevice);
    if (!NT_SUCCESS(Status)) return Status;

    Vcb = (PEXT4_VCB)VolumeDevice->DeviceExtension;
    RtlZeroMemory(Vcb, sizeof(*Vcb));
    Vcb->Magic = EXT4_VCB_MAGIC;
    Vcb->DeviceObject = VolumeDevice;
    Vcb->TargetDevice = Target;
    Vcb->Vpb = Vpb;
    Vcb->ReadOnly = TRUE;
    Vcb->SectorSize = 512;
    ExInitializeResourceLite(&Vcb->VcbResource);
    InitializeListHead(&Vcb->FcbList);

    (void)Ext4GetSectorSize(Target, &Vcb->SectorSize);

    Vcb->BlkDev.ctx = Vcb;
    Vcb->BlkDev.read = Ext4BlkDevRead;
    Vcb->BlkDev.write = AllowWrite ? Ext4BlkDevWrite : NULL;
    Vcb->BlkDev.flush = AllowWrite ? Ext4BlkDevFlush : NULL;

    /* Selalu mount read-only dulu. Mode R/W hanya dibuka bila volume ada
     * di allowlist WriteVolumeUuid, sehingga AllowWrite=1 tidak pernah
     * menyentuh partisi ext4 lain (mis. partisi Linux yang sedang live). */
    Error = ext4_mount(&Vcb->Ext4Fs, &Vcb->BlkDev);
    if (Error == EXT4_OK && AllowWrite) {
        if (!Ext4UuidAllowed(Vcb->Ext4Fs.sb.s_uuid, &Policy)) {
            DbgPrint("ext4drv: volume tidak ada di WriteVolumeUuid, read-only\n");
            Vcb->BlkDev.write = NULL;
            Vcb->BlkDev.flush = NULL;
        } else {
            ext4_unmount(&Vcb->Ext4Fs);
            Error = ext4_mount_rw(&Vcb->Ext4Fs, &Vcb->BlkDev);
            if (Error == EXT4_OK) {
                /* ext4_mount_rw() sudah menandai volume tidak bersih
                 * (VALID_FS clear) selama di-mount R/W. */
                Vcb->ReadOnly = FALSE;
            }
            if (Error != EXT4_OK) {
                if (Vcb->Ext4Fs.dev) ext4_unmount(&Vcb->Ext4Fs);
                Vcb->BlkDev.write = NULL;
                Vcb->BlkDev.flush = NULL;
                Error = ext4_mount(&Vcb->Ext4Fs, &Vcb->BlkDev);
                if (Error == EXT4_OK) Vcb->ReadOnly = TRUE;
            }
        }
    }

    if (Error != EXT4_OK) {
        Status = (Error == EXT4_ERR_CORRUPT || Error == EXT4_ERR_NOT_SUPPORTED)
                     ? STATUS_UNRECOGNIZED_VOLUME
                     : STATUS_UNSUCCESSFUL;
        goto Fail;
    }

    Vcb->NeedsRecovery = BooleanFlagOn(Vcb->Ext4Fs.sb.s_feature_incompat,
                                       EXT4_FEATURE_INCOMPAT_RECOVER);
    if (Vcb->NeedsRecovery) Vcb->ReadOnly = TRUE;

    Vpb->DeviceObject = VolumeDevice;
    Vpb->RealDevice = Target;
    Vpb->Flags |= VPB_MOUNTED;
    Vpb->SerialNumber = Ext4VolumeSerial(&Vcb->Ext4Fs);
    VolumeDevice->Flags &= ~DO_DEVICE_INITIALIZING;

    DbgPrint("ext4drv: mounted %s volume, block_size=%u groups=%u sector=%u\n",
             Vcb->ReadOnly ? "read-only" : "read-write",
             Vcb->Ext4Fs.block_size, Vcb->Ext4Fs.groups_count, Vcb->SectorSize);
    return STATUS_SUCCESS;

Fail:
    if (Vcb && Vcb->Ext4Fs.dev) ext4_unmount(&Vcb->Ext4Fs);
    if (Vcb) ExDeleteResourceLite(&Vcb->VcbResource);
    if (VolumeDevice) IoDeleteDevice(VolumeDevice);
    return Status;
}

/* Mount dan prepare-unload diserialisasi: prepare memegang resource yang
 * sama saat memeriksa device volume, jadi tidak ada mount yang bisa lolos
 * setelah flag unload diset. */
static NTSTATUS Ext4MountVolume(_In_ PDEVICE_OBJECT ControlDevice,
                                _In_ PIRP Irp) {
    NTSTATUS Status;

    ExAcquireResourceExclusiveLite(&Ext4MountResource, TRUE);
    if (Ext4UnloadPrepared) {
        Status = STATUS_UNRECOGNIZED_VOLUME;
    } else {
        Status = Ext4MountVolumeInternal(ControlDevice, Irp);
    }
    ExReleaseResourceLite(&Ext4MountResource);
    return Status;
}

/* ------------------------------------------------------- volume control */

static PEXT4_VCB Ext4VolumeVcb(_In_ PDEVICE_OBJECT DeviceObject) {
    PEXT4_VCB Vcb = (PEXT4_VCB)DeviceObject->DeviceExtension;
    if (!Vcb || Vcb->Magic != EXT4_VCB_MAGIC) return NULL;
    return Vcb;
}

/* FSCTL volume hanya sah dari open volume (\\.\X:), bukan dari file/folder.
 * Tanpa pemeriksaan ini handle file biasa bisa mengunci/mendismount volume. */
static PEXT4_CCB Ext4VolumeCcb(_In_ PFILE_OBJECT FileObject) {
    PEXT4_CCB Ccb = FileObject ? (PEXT4_CCB)FileObject->FsContext2 : NULL;
    if (!Ccb || !Ccb->IsVolumeOpen) return NULL;
    return Ccb;
}

/* Jumlah handle yang masih terbuka, dipakai untuk memastikan lock/dismount
 * hanya berhasil bila tidak ada pemakai lain. Dipanggil dengan VcbResource
 * dipegang eksklusif; OpenHandleCount juga diubah di bawah resource yang sama. */
static ULONG Ext4CountOpenHandlesLocked(_In_ PEXT4_VCB Vcb) {
    PLIST_ENTRY Entry;
    ULONG Count = 0;

    for (Entry = Vcb->FcbList.Flink; Entry != &Vcb->FcbList;
         Entry = Entry->Flink) {
        PEXT4_FCB Fcb = CONTAINING_RECORD(Entry, EXT4_FCB, NextFcb);
        Count += Fcb->OpenHandleCount;
    }
    return Count;
}

static NTSTATUS Ext4LockVolume(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = Stack->FileObject;
    PEXT4_VCB Vcb = Ext4VolumeVcb(DeviceObject);
    NTSTATUS Status = STATUS_SUCCESS;

    if (!Vcb || !FileObject) {
        return Ext4CompleteIrp(Irp, STATUS_INVALID_PARAMETER, 0);
    }
    if (!Ext4VolumeCcb(FileObject)) {
        return Ext4CompleteIrp(Irp, STATUS_INVALID_PARAMETER, 0);
    }

    FsRtlNotifyVolumeEvent(FileObject, FSRTL_VOLUME_LOCK);

    ExAcquireResourceExclusiveLite(&Vcb->VcbResource, TRUE);
    if (Vcb->VolumeLockFileObject != NULL) {
        if (Vcb->VolumeLockFileObject == FileObject) {
            Vcb->VolumeLockCount++;
        } else {
            Status = STATUS_ACCESS_DENIED;
        }
    } else if (Ext4CountOpenHandlesLocked(Vcb) > 1) {
        Status = STATUS_ACCESS_DENIED;
    } else {
        Vcb->VolumeLockFileObject = FileObject;
        Vcb->VolumeLockCount = 1;
        Ext4SetVpbLocked(Vcb, TRUE);
    }
    ExReleaseResourceLite(&Vcb->VcbResource);

    if (!NT_SUCCESS(Status)) {
        FsRtlNotifyVolumeEvent(FileObject, FSRTL_VOLUME_LOCK_FAILED);
    }
    return Ext4CompleteIrp(Irp, Status, 0);
}

static NTSTATUS Ext4UnlockVolume(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = Stack->FileObject;
    PEXT4_VCB Vcb = Ext4VolumeVcb(DeviceObject);
    NTSTATUS Status = STATUS_SUCCESS;

    if (!Vcb || !FileObject) {
        return Ext4CompleteIrp(Irp, STATUS_INVALID_PARAMETER, 0);
    }
    if (!Ext4VolumeCcb(FileObject)) {
        return Ext4CompleteIrp(Irp, STATUS_INVALID_PARAMETER, 0);
    }

    ExAcquireResourceExclusiveLite(&Vcb->VcbResource, TRUE);
    if (Vcb->VolumeLockFileObject != FileObject) {
        Status = STATUS_NOT_LOCKED;
    } else if (Vcb->VolumeLockCount > 1) {
        Vcb->VolumeLockCount--;
    } else {
        Vcb->VolumeLockFileObject = NULL;
        Vcb->VolumeLockCount = 0;
        Ext4SetVpbLocked(Vcb, FALSE);
    }
    ExReleaseResourceLite(&Vcb->VcbResource);

    if (NT_SUCCESS(Status)) {
        FsRtlNotifyVolumeEvent(FileObject, FSRTL_VOLUME_UNLOCK);
    }
    return Ext4CompleteIrp(Irp, Status, 0);
}

static NTSTATUS Ext4DismountVolume(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = Stack->FileObject;
    PEXT4_VCB Vcb = Ext4VolumeVcb(DeviceObject);
    NTSTATUS Status = STATUS_SUCCESS;
    int Error;

    if (!Vcb || !FileObject) {
        return Ext4CompleteIrp(Irp, STATUS_INVALID_PARAMETER, 0);
    }
    if (!Ext4VolumeCcb(FileObject)) {
        return Ext4CompleteIrp(Irp, STATUS_INVALID_PARAMETER, 0);
    }

    FsRtlNotifyVolumeEvent(FileObject, FSRTL_VOLUME_DISMOUNT);

    ExAcquireResourceExclusiveLite(&Vcb->VcbResource, TRUE);
    if (Vcb->VolumeLockFileObject != NULL &&
        Vcb->VolumeLockFileObject != FileObject) {
        Status = STATUS_ACCESS_DENIED;
    } else if (Ext4CountOpenHandlesLocked(Vcb) > 1) {
        Status = STATUS_ACCESS_DENIED;
    } else {
        /* Commit metadata dan flush perangkat sebelum mount point dilepas.
         * Volume tetap dikenal FSD agar mount point baru bisa dipasang lagi
         * tanpa reboot; mountvol menghapus mount point setelah ini sukses. */
        if (!Vcb->ReadOnly && Vcb->Ext4Fs.writable) {
            Error = ext4_flush(&Vcb->Ext4Fs);
            if (Error != EXT4_OK) {
                Status = Ext4MapError(Error);
            }
        }
        if (NT_SUCCESS(Status) && Vcb->VolumeLockFileObject == NULL) {
            /* Dismount tanpa lock sebelumnya: pegang lock sampai handle
             * ditutup agar unlock/close berikutnya konsisten. */
            Vcb->VolumeLockFileObject = FileObject;
            Vcb->VolumeLockCount = 1;
            Ext4SetVpbLocked(Vcb, TRUE);
        }
    }
    ExReleaseResourceLite(&Vcb->VcbResource);

    if (!NT_SUCCESS(Status)) {
        FsRtlNotifyVolumeEvent(FileObject, FSRTL_VOLUME_DISMOUNT_FAILED);
    }
    return Ext4CompleteIrp(Irp, Status, 0);
}

NTSTATUS Ext4FileSystemControl(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS Status = STATUS_INVALID_DEVICE_REQUEST;

    switch (Stack->MinorFunction) {
    case IRP_MN_USER_FS_REQUEST:
        if (Stack->Parameters.FileSystemControl.FsControlCode ==
            FSCTL_LOCK_VOLUME) {
            return Ext4LockVolume(DeviceObject, Irp);
        }
        if (Stack->Parameters.FileSystemControl.FsControlCode ==
            FSCTL_UNLOCK_VOLUME) {
            return Ext4UnlockVolume(DeviceObject, Irp);
        }
        if (Stack->Parameters.FileSystemControl.FsControlCode ==
            FSCTL_DISMOUNT_VOLUME) {
            return Ext4DismountVolume(DeviceObject, Irp);
        }
        if (Stack->Parameters.FileSystemControl.FsControlCode ==
            FSCTL_GET_REPARSE_POINT) {
            return Ext4GetReparsePoint(DeviceObject, Irp);
        }
        if (Stack->Parameters.FileSystemControl.FsControlCode ==
            FSCTL_SET_REPARSE_POINT) {
            return Ext4SetReparsePoint(DeviceObject, Irp);
        }
        if (Stack->Parameters.FileSystemControl.FsControlCode ==
            FSCTL_DELETE_REPARSE_POINT) {
            return Ext4DeleteReparsePoint(DeviceObject, Irp);
        }
        Status = STATUS_NOT_SUPPORTED;
        break;
    case IRP_MN_MOUNT_VOLUME:
        Status = Ext4MountVolume(DeviceObject, Irp);
        break;
    case IRP_MN_VERIFY_VOLUME: {
        PVPB Vpb = Stack->Parameters.VerifyVolume.Vpb;
        if (Vpb && Vpb->DeviceObject) {
            PEXT4_VCB Vcb = (PEXT4_VCB)Vpb->DeviceObject->DeviceExtension;
            if (Vcb && Vcb->Magic == EXT4_VCB_MAGIC &&
                Vcb->DeviceObject == Vpb->DeviceObject) {
                Status = STATUS_SUCCESS;
            }
        }
        break;
    }
    default:
        break;
    }

    return Ext4CompleteIrp(Irp, Status, 0);
}

NTSTATUS Ext4Dispatch(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    UNREFERENCED_PARAMETER(DeviceObject);
    return Ext4CompleteIrp(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
}

/* --------------------------------------------------------------- driver */

/* DEVOBJ_EXTENSION privat yang menyimpan ExtensionFlags. Layout ini tidak
 * diekspor WDK, tetapi tidak berubah sejak NT 3.51 dan dipakai driver
 * filesystem lain untuk membaca DOE_UNLOAD_PENDING. Type dan DeviceObject
 * di depan dipakai sebagai penjaga sebelum membaca flag. */
typedef struct _EXT4_DEVOBJ_EXTENSION {
    CSHORT          Type;
    USHORT          Size;
    PDEVICE_OBJECT  DeviceObject;
    ULONG           PowerFlags;
    PVOID           Dope;
    ULONG           ExtensionFlags;
} EXT4_DEVOBJ_EXTENSION, *PEXT4_DEVOBJ_EXTENSION;

#define EXT4_DOE_UNLOAD_PENDING 0x00000001
#define EXT4_UNLOAD_POLL_MS     10

/* Jejak unload di service key. Dipakai saat sc stop macet: reg query
 * HKLM\SYSTEM\CurrentControlSet\Services\<service> /v UnloadStep
 * menunjukkan langkah terakhir yang sempat dijalankan. */
static VOID Ext4UnloadMark(_In_ PCWSTR Name, _In_ ULONG Value) {
    if (Ext4RegistryPath.Buffer) {
        (VOID)RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE,
                                    Ext4RegistryPath.Buffer, Name,
                                    REG_DWORD, &Value, sizeof(Value));
    }
}

static PEXT4_DEVOBJ_EXTENSION Ext4DevObjExtension(
    _In_ PDEVICE_OBJECT DeviceObject
) {
    PEXT4_DEVOBJ_EXTENSION Extension =
        (PEXT4_DEVOBJ_EXTENSION)DeviceObject->DeviceObjectExtension;

    if (Extension == NULL ||
        Extension->Type != IO_TYPE_DEVICE_OBJECT_EXTENSION ||
        Extension->DeviceObject != DeviceObject) {
        return NULL;
    }
    return Extension;
}

/* Cadangan bila layout DEVOBJ_EXTENSION tidak dikenal: setelah "sc stop",
 * I/O manager menolak membuka device yang sudah ditandai unload. */
static BOOLEAN Ext4UnloadPendingByOpen(VOID) {
    OBJECT_ATTRIBUTES Attributes;
    UNICODE_STRING Name;
    IO_STATUS_BLOCK IoStatus;
    HANDLE Handle = NULL;
    NTSTATUS Status;

    RtlInitUnicodeString(&Name, EXT4_CONTROL_DEVICE_NAME);
    InitializeObjectAttributes(&Attributes, &Name,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                               NULL, NULL);
    Status = ZwOpenFile(&Handle, FILE_READ_ATTRIBUTES, &Attributes, &IoStatus,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
    if (NT_SUCCESS(Status)) {
        ZwClose(Handle);
        return FALSE;
    }
    return (Status == STATUS_NO_SUCH_DEVICE || Status == STATUS_DELETE_PENDING);
}

static BOOLEAN Ext4IsUnloadPending(_In_ PDEVICE_OBJECT DeviceObject) {
    PEXT4_DEVOBJ_EXTENSION Extension;

    if (Ext4UnloadFlagUsable) {
        Extension = Ext4DevObjExtension(DeviceObject);
        if (Extension != NULL) {
            if ((Extension->ExtensionFlags & EXT4_DOE_UNLOAD_PENDING) != 0) {
                Ext4UnloadMark(L"UnloadDetect", 1);
                return TRUE;
            }
            return FALSE;
        }
    }

    if (Ext4UnloadPendingByOpen()) {
        Ext4UnloadMark(L"UnloadDetect", 2);
        return TRUE;
    }
    return FALSE;
}

static VOID Ext4FreeRegistryPath(VOID) {
    if (Ext4RegistryPath.Buffer) {
        ExFreePoolWithTag(Ext4RegistryPath.Buffer, EXT4_UUID_POOL_TAG);
        RtlZeroMemory(&Ext4RegistryPath, sizeof(Ext4RegistryPath));
    }
}

/* Unregister filesystem lalu hapus control device. Pointer ditukar lebih
 * dulu supaya thread pemantau dan Ext4Unload tidak menghapus device yang
 * sama dua kali. */
static VOID Ext4DeleteControlDevice(VOID) {
    PDEVICE_OBJECT Control = (PDEVICE_OBJECT)InterlockedExchangePointer(
        (PVOID volatile *)&Ext4ControlDevice, NULL);
    UNICODE_STRING DosName;

    if (!Control) return;

    RtlInitUnicodeString(&DosName, EXT4_CONTROL_DOS_NAME);
    IoDeleteSymbolicLink(&DosName);

    if (InterlockedExchange(&Ext4FileSystemRegistered, FALSE)) {
        IoUnregisterFileSystem(Control);
    }
    IoDeleteDevice(Control);
    DbgPrint("ext4drv: control device removed\n");
}

/* Lepaskan self-handle. Deferred TRUE dipakai thread pemantau: file object
 * tetap direferensikan sampai system worker menghapusnya, sehingga device
 * terakhir baru hilang di sana dan DriverUnload tidak berjalan di stack
 * thread pemantau. */
static VOID Ext4ReleaseSelfHandle(_In_ BOOLEAN Deferred) {
    HANDLE Handle = (HANDLE)InterlockedExchangePointer(
        (PVOID volatile *)&Ext4SelfHandle, NULL);
    PFILE_OBJECT FileObject = NULL;
    NTSTATUS Status;

    if (!Handle) return;

    if (!Deferred) {
        ZwClose(Handle);
        return;
    }

    Status = ObReferenceObjectByHandle(Handle, 0, *IoFileObjectType,
                                       KernelMode, (PVOID *)&FileObject, NULL);
    ZwClose(Handle);
    if (NT_SUCCESS(Status)) {
        ObDereferenceObjectDeferDelete(FileObject);
    }
}

/* Thread pemantau: dipicu IOCTL prepare-unload, menunggu "sc stop" menandai
 * control device, lalu menyelesaikan unload sendiri. */
static VOID Ext4UnloadWatchThread(_In_ PVOID Context) {
    LARGE_INTEGER Interval;

    UNREFERENCED_PARAMETER(Context);

    KeWaitForSingleObject(&Ext4UnloadRequest, Executive, KernelMode, FALSE, NULL);
    Ext4UnloadMark(L"UnloadStep", 3);

    for (;;) {
        PDEVICE_OBJECT Control;

        if (InterlockedCompareExchange(&Ext4UnloadStop, 0, 0) != 0) {
            Ext4UnloadMark(L"UnloadStep", 7);
            PsTerminateSystemThread(STATUS_SUCCESS);
        }

        Control = Ext4ControlDevice;
        if (!Control) break;
        if (Ext4IsUnloadPending(Control)) break;

        Interval.QuadPart = -EXT4_UNLOAD_POLL_MS * 1000 * 10;
        KeDelayExecutionThread(KernelMode, FALSE, &Interval);
    }

    Ext4UnloadMark(L"UnloadStep", 4);
    DbgPrint("ext4drv: unload pending, tearing down control device\n");
    Ext4DeleteControlDevice();
    Ext4UnloadMark(L"UnloadStep", 5);
    Ext4ReleaseSelfHandle(TRUE);
    Ext4UnloadMark(L"UnloadStep", 6);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* Dipanggil dari Ext4Unload. Bila unload datang lewat jalur lain (tanpa
 * prepare), hentikan thread pemantau supaya tidak ikut menghapus device
 * saat DriverUnload sudah berjalan. */
static VOID Ext4StopUnloadWatch(VOID) {
    InterlockedExchange(&Ext4UnloadStop, TRUE);
    KeSetEvent(&Ext4UnloadRequest, IO_NO_INCREMENT, FALSE);

    if (Ext4UnloadThread) {
        KeWaitForSingleObject(Ext4UnloadThread, Executive, KernelMode,
                              FALSE, NULL);
        ObDereferenceObject(Ext4UnloadThread);
        Ext4UnloadThread = NULL;
    }
    Ext4ReleaseSelfHandle(FALSE);
}

NTSTATUS Ext4DeviceControl(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    ULONG ControlCode = Stack->Parameters.DeviceIoControl.IoControlCode;
    PDEVICE_OBJECT Device;

    /* Jejak kode terakhir: membedakan IOCTL yang tidak sampai ke driver,
     * kode yang salah, dan handler yang berjalan. */
    Ext4UnloadMark(L"UnloadIoctlCode", ControlCode);

    if (DeviceObject != Ext4ControlDevice) {
        Ext4UnloadMark(L"UnloadStep", 20);
        return Ext4CompleteIrp(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
    if (ControlCode != EXT4_IOCTL_PREPARE_UNLOAD &&
        ControlCode != EXT4_IOCTL_PREPARE_UNLOAD_READ) {
        Ext4UnloadMark(L"UnloadStep", 21);
        return Ext4CompleteIrp(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }

    /* Resource yang sama dipakai Ext4MountVolume: setelah flag diset tidak
     * ada mount baru yang bisa lolos di antara pemeriksaan dan sc stop. */
    ExAcquireResourceExclusiveLite(&Ext4MountResource, TRUE);

    if (Ext4UnloadPrepared) {
        ExReleaseResourceLite(&Ext4MountResource);
        return Ext4CompleteIrp(Irp, STATUS_SUCCESS, 0);
    }

    /* Jangan lepas driver selama masih ada volume ext4 yang ter-mount.
     * Setup dan aplikasi sudah memeriksa ini, driver mengulanginya agar
     * IOCTL tidak bisa memutus volume yang sedang dipakai. */
    for (Device = DeviceObject->DriverObject->DeviceObject;
         Device;
         Device = Device->NextDevice) {
        if (Device != DeviceObject) {
            ExReleaseResourceLite(&Ext4MountResource);
            return Ext4CompleteIrp(Irp, STATUS_DEVICE_BUSY, 0);
        }
    }

    InterlockedExchange(&Ext4UnloadPrepared, TRUE);
    ExReleaseResourceLite(&Ext4MountResource);
    Ext4UnloadMark(L"UnloadStep", 1);

    /* Unregister di luar Ext4MountResource: IoUnregisterFileSystem memegang
     * database filesystem I/O manager secara exclusive, sementara mount yang
     * sedang berjalan memegangnya shared lalu menunggu Ext4MountResource.
     * Urutan ini juga yang membuat sc stop hanya perlu menandai device. */
    if (InterlockedExchange(&Ext4FileSystemRegistered, FALSE)) {
        IoUnregisterFileSystem(DeviceObject);
    }
    Ext4UnloadMark(L"UnloadStep", 2);

    DbgPrint("ext4drv: prepare unload\n");
    KeSetEvent(&Ext4UnloadRequest, IO_NO_INCREMENT, FALSE);
    return Ext4CompleteIrp(Irp, STATUS_SUCCESS, 0);
}

VOID Ext4Unload(_In_ PDRIVER_OBJECT DriverObject) {
    PDEVICE_OBJECT Device;

    Ext4UnloadMark(L"UnloadStep", 8);
    Ext4StopUnloadWatch();
    Ext4UnloadMark(L"UnloadStep", 9);

    if (Ext4ControlDevice) {
        Ext4DeleteControlDevice();
    }

    Device = DriverObject->DeviceObject;
    while (Device) {
        PDEVICE_OBJECT Next = Device->NextDevice;
        /* Control device tidak punya extension dan mungkin masih tertunda
         * penghapusannya; jangan IoDeleteDevice dua kali. */
        if (Device->DeviceExtension) {
            PEXT4_VCB Vcb = (PEXT4_VCB)Device->DeviceExtension;
            if (Vcb->Magic == EXT4_VCB_MAGIC) {
                Ext4UnmountVcb(Vcb);
            }
            IoDeleteDevice(Device);
        }
        Device = Next;
    }
    Ext4UnloadMark(L"UnloadStep", 10);

    if (Ext4ControlDeviceRef) {
        ObDereferenceObject(Ext4ControlDeviceRef);
        Ext4ControlDeviceRef = NULL;
    }
    Ext4UnloadMark(L"UnloadStep", 11);

    ExDeleteResourceLite(&Ext4MountResource);
    Ext4FreeRegistryPath();
    DbgPrint("ext4drv: unloaded\n");
}

static BOOLEAN Ext4QueryAllowWriteValue(_In_ HANDLE Key) {
    UCHAR Buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    UNICODE_STRING ValueName;
    ULONG ResultLength = 0;
    NTSTATUS Status;

    RtlInitUnicodeString(&ValueName, L"AllowWrite");
    Status = ZwQueryValueKey(Key, &ValueName, KeyValuePartialInformation,
                             Buffer, sizeof(Buffer), &ResultLength);
    if (NT_SUCCESS(Status)) {
        PKEY_VALUE_PARTIAL_INFORMATION Info = (PKEY_VALUE_PARTIAL_INFORMATION)Buffer;
        if (Info->Type == REG_DWORD && Info->DataLength >= sizeof(ULONG)) {
            return (*(PULONG)Info->Data) != 0;
        }
    }
    return FALSE;
}

/* WriteVolumeUuid = UUID volume ext4 yang boleh dibuka R/W, mis.
 * "d61889ca48a14a0eb367f3bb4c68814b". Tanpa nilai ini semua volume
 * tetap read-only meskipun AllowWrite=1. */
static VOID Ext4QueryWriteUuidValue(_In_ HANDLE Key,
                                    _Inout_ EXT4_WRITE_POLICY *Policy) {
    UCHAR Buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) +
                 EXT4_UUID_MAX_CHARS * sizeof(WCHAR)];
    UNICODE_STRING ValueName;
    ULONG ResultLength = 0;
    NTSTATUS Status;
    ULONG Chars;

    RtlInitUnicodeString(&ValueName, L"WriteVolumeUuid");
    Status = ZwQueryValueKey(Key, &ValueName, KeyValuePartialInformation,
                             Buffer, sizeof(Buffer), &ResultLength);
    if (!NT_SUCCESS(Status)) return;

    PKEY_VALUE_PARTIAL_INFORMATION Info = (PKEY_VALUE_PARTIAL_INFORMATION)Buffer;
    if (Info->Type != REG_SZ || Info->DataLength < sizeof(WCHAR) ||
        Info->DataLength > EXT4_UUID_MAX_CHARS * sizeof(WCHAR)) {
        return;
    }

    Chars = Info->DataLength / sizeof(WCHAR);
    const WCHAR *Data = (const WCHAR *)Info->Data;
    while (Chars && Data[Chars - 1] == L'\0') Chars--;
    if (Chars == 0 || Chars > EXT4_UUID_MAX_CHARS) return;

    RtlCopyMemory(Policy->Uuid, Data, Chars * sizeof(WCHAR));
    Policy->Uuid[Chars] = L'\0';
    Policy->UuidChars = Chars;
}

/* Kebijakan dibaca ulang setiap mount supaya perubahan registry hanya
 * berlaku untuk volume yang di-mount setelahnya. Mount yang sedang aktif
 * tidak berubah mode. */
static BOOLEAN Ext4ReadWritePolicy(_In_ PUNICODE_STRING RegistryPath,
                                   _Out_ EXT4_WRITE_POLICY *Policy) {
    OBJECT_ATTRIBUTES Attributes;
    HANDLE Key = NULL;
    BOOLEAN Allow = FALSE;

    RtlZeroMemory(Policy, sizeof(*Policy));
    if (!RegistryPath || !RegistryPath->Buffer || RegistryPath->Length == 0) {
        return FALSE;
    }

    InitializeObjectAttributes(&Attributes, RegistryPath,
                               OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
                               NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&Key, KEY_READ, &Attributes))) {
        return FALSE;
    }

    Allow = Ext4QueryAllowWriteValue(Key);
    Ext4QueryWriteUuidValue(Key, Policy);

    OBJECT_ATTRIBUTES SubAttributes;
    UNICODE_STRING SubName;
    HANDLE SubKey = NULL;

    RtlInitUnicodeString(&SubName, L"Parameters");
    InitializeObjectAttributes(&SubAttributes, &SubName,
                               OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
                               Key, NULL);
    if (NT_SUCCESS(ZwOpenKey(&SubKey, KEY_READ, &SubAttributes))) {
        if (!Allow) Allow = Ext4QueryAllowWriteValue(SubKey);
        Ext4QueryWriteUuidValue(SubKey, Policy);
        ZwClose(SubKey);
    }
    ZwClose(Key);
    Policy->Allow = Allow;
    return Allow;
}

/* Cocokkan s_uuid biner dengan nilai registry. Menerima huruf besar/kecil
 * serta pemisah '-' dan kurung kurawal agar UUID dari blkid/GUID Windows
 * bisa ditempel apa adanya. */
static BOOLEAN Ext4UuidAllowed(const uint8_t *Uuid,
                               _In_ const EXT4_WRITE_POLICY *Policy) {
    static const WCHAR Hex[] = L"0123456789abcdef";
    WCHAR Target[32];
    ULONG Index;
    ULONG Pos = 0;

    if (!Policy->Allow || Policy->UuidChars == 0) return FALSE;

    for (Index = 0; Index < 16; Index++) {
        Target[Index * 2] = Hex[Uuid[Index] >> 4];
        Target[Index * 2 + 1] = Hex[Uuid[Index] & 0x0F];
    }

    for (Index = 0; Index < Policy->UuidChars; Index++) {
        WCHAR Ch = Policy->Uuid[Index];
        if (Ch == L'-' || Ch == L'{' || Ch == L'}') continue;
        if (Pos >= 32) return FALSE;
        if (Ch >= L'A' && Ch <= L'F') Ch = (WCHAR)(Ch - L'A' + L'a');
        if (Ch != Target[Pos]) return FALSE;
        Pos++;
    }
    return Pos == 32;
}

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath) {
    PDEVICE_OBJECT ControlDevice = NULL;
    EXT4_WRITE_POLICY Policy;
    UNICODE_STRING DeviceName;
    UNICODE_STRING DosName;
    UNICODE_STRING Sddl;
    NTSTATUS Status;
    ULONG Index;

    ExInitializeResourceLite(&Ext4MountResource);
    KeInitializeEvent(&Ext4UnloadRequest, NotificationEvent, FALSE);

    /* Simpan salinan path registry; kebijakan R/W dibaca ulang pada setiap
     * mount agar perubahan AllowWrite/WriteVolumeUuid tidak perlu reboot. */
    if (RegistryPath && RegistryPath->Buffer && RegistryPath->Length) {
        Ext4RegistryPath.Buffer =
            (PWCHAR)ExAllocatePool2(POOL_FLAG_PAGED,
                                    RegistryPath->Length + sizeof(WCHAR),
                                    EXT4_UUID_POOL_TAG);
        if (Ext4RegistryPath.Buffer) {
            Ext4RegistryPath.Length = RegistryPath->Length;
            Ext4RegistryPath.MaximumLength =
                (USHORT)(RegistryPath->Length + sizeof(WCHAR));
            RtlCopyMemory(Ext4RegistryPath.Buffer, RegistryPath->Buffer,
                          RegistryPath->Length);
            Ext4RegistryPath.Buffer[RegistryPath->Length / sizeof(WCHAR)] = L'\0';
        }
    }
    Ext4ReadWritePolicy(&Ext4RegistryPath, &Policy);

    for (Index = 0; Index <= IRP_MJ_MAXIMUM_FUNCTION; Index++) {
        DriverObject->MajorFunction[Index] = Ext4Dispatch;
    }

    DriverObject->MajorFunction[IRP_MJ_FILE_SYSTEM_CONTROL] = Ext4FileSystemControl;
    DriverObject->MajorFunction[IRP_MJ_CREATE]               = Ext4Create;
    DriverObject->MajorFunction[IRP_MJ_CLOSE]                = Ext4Close;
    DriverObject->MajorFunction[IRP_MJ_CLEANUP]              = Ext4Cleanup;
    DriverObject->MajorFunction[IRP_MJ_READ]                 = Ext4Read;
    DriverObject->MajorFunction[IRP_MJ_WRITE]                = Ext4Write;
    DriverObject->MajorFunction[IRP_MJ_QUERY_INFORMATION]    = Ext4QueryInformation;
    DriverObject->MajorFunction[IRP_MJ_SET_INFORMATION]      = Ext4SetInformation;
    DriverObject->MajorFunction[IRP_MJ_QUERY_VOLUME_INFORMATION] = Ext4QueryVolumeInformation;
    DriverObject->MajorFunction[IRP_MJ_SET_VOLUME_INFORMATION]   = Ext4SetVolumeInformation;
    DriverObject->MajorFunction[IRP_MJ_DIRECTORY_CONTROL]    = Ext4DirectoryControl;
    DriverObject->MajorFunction[IRP_MJ_FLUSH_BUFFERS]        = Ext4FlushBuffers;
    DriverObject->MajorFunction[IRP_MJ_SHUTDOWN]             = Ext4Shutdown;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL]       = Ext4DeviceControl;
    DriverObject->DriverUnload = Ext4Unload;

    /* Control device diberi nama dan symlink \\.\ext4drv supaya setup,
     * uninstaller, dan aplikasi bisa mengirim IOCTL prepare-unload.
     * SDDL membatasi akses ke SYSTEM dan Administrators. */
    RtlInitUnicodeString(&DeviceName, EXT4_CONTROL_DEVICE_NAME);
    RtlInitUnicodeString(&Sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");
    Status = IoCreateDeviceSecure(
        DriverObject,
        0,
        &DeviceName,
        FILE_DEVICE_DISK_FILE_SYSTEM,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &Sddl,
        NULL,
        &ControlDevice);
    if (!NT_SUCCESS(Status)) {
        Ext4FreeRegistryPath();
        return Status;
    }

    ControlDevice->Flags &= ~DO_DEVICE_INITIALIZING;

    RtlInitUnicodeString(&DosName, EXT4_CONTROL_DOS_NAME);
    IoDeleteSymbolicLink(&DosName);
    Status = IoCreateSymbolicLink(&DosName, &DeviceName);
    if (!NT_SUCCESS(Status)) {
        IoDeleteDevice(ControlDevice);
        Ext4FreeRegistryPath();
        return Status;
    }

    Ext4ControlDevice = ControlDevice;

    /* Device yang baru dibuat tidak boleh membawa flag pending. Bila layout
     * DEVOBJ_EXTENSION tidak dikenal, watcher hanya memakai fallback open. */
    {
        PEXT4_DEVOBJ_EXTENSION Extension = Ext4DevObjExtension(ControlDevice);
        Ext4UnloadFlagUsable = (Extension != NULL &&
                                (Extension->ExtensionFlags & 0x1F) == 0);
        Ext4UnloadMark(L"UnloadFlagsAtLoad",
                       Extension ? Extension->ExtensionFlags : 0xFFFFFFFF);
        Ext4UnloadMark(L"UnloadStep", 0);
    }

    /* Self-handle: referensi file object inilah yang nanti dilepas untuk
     * memicu penghapusan device terakhir setelah "sc stop". */
    {
        OBJECT_ATTRIBUTES Attributes;
        IO_STATUS_BLOCK IoStatus;
        HANDLE Handle = NULL;

        InitializeObjectAttributes(&Attributes, &DeviceName,
                                   OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                                   NULL, NULL);
        Status = ZwCreateFile(&Handle, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                              &Attributes, &IoStatus, NULL, 0,
                              FILE_SHARE_READ | FILE_SHARE_WRITE,
                              FILE_OPEN, 0, NULL, 0);
        if (!NT_SUCCESS(Status)) {
            DbgPrint("ext4drv: cannot open own control device (%08X)\n", Status);
            Ext4DeleteControlDevice();
            Ext4FreeRegistryPath();
            return Status;
        }
        Ext4SelfHandle = Handle;
    }

    /* Thread pemantau. Bila tidak bisa dibuat, lebih baik gagal load:
     * service tanpa pemantau akan macet STOP_PENDING saat sc stop. */
    {
        HANDLE ThreadHandle = NULL;

        Status = PsCreateSystemThread(&ThreadHandle, THREAD_ALL_ACCESS, NULL,
                                      NULL, NULL, Ext4UnloadWatchThread, NULL);
        if (NT_SUCCESS(Status)) {
            NTSTATUS ReferenceStatus = ObReferenceObjectByHandle(
                ThreadHandle, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                (PVOID *)&Ext4UnloadThread, NULL);
            if (!NT_SUCCESS(ReferenceStatus)) {
                /* Thread sudah berjalan tanpa referensi; minta berhenti dan
                 * tunggu lewat handle sebelum membersihkan device. */
                InterlockedExchange(&Ext4UnloadStop, TRUE);
                KeSetEvent(&Ext4UnloadRequest, IO_NO_INCREMENT, FALSE);
                ZwWaitForSingleObject(ThreadHandle, FALSE, NULL);
                Status = ReferenceStatus;
            }
            ZwClose(ThreadHandle);
        }
        if (!NT_SUCCESS(Status)) {
            DbgPrint("ext4drv: cannot start unload watch thread (%08X)\n", Status);
            Ext4ReleaseSelfHandle(FALSE);
            Ext4DeleteControlDevice();
            Ext4FreeRegistryPath();
            return Status;
        }
    }

    IoRegisterFileSystem(ControlDevice);
    InterlockedExchange(&Ext4FileSystemRegistered, TRUE);

    /* Referensi ekstra ditahan sampai akhir Ext4Unload, seperti referensi
     * pada file system device di driver referensi. Tanpa ini device object
     * bisa hilang sebelum DriverUnload selesai memakai Ext4RegistryPath. */
    ObReferenceObject(ControlDevice);
    Ext4ControlDeviceRef = ControlDevice;

    DbgPrint("ext4drv: loaded (allowwrite=%s, uuid=%s)\n",
             Policy.Allow ? "enabled" : "disabled",
             Policy.UuidChars ? "set" : "none");
    return STATUS_SUCCESS;
}
