using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

// Helper kecil untuk meminta driver ext4drv melepas control device sebelum
// "sc stop". Driver filesystem yang masih memiliki device object tidak akan
// pernah dipanggil DriverUnload oleh Windows; sc stop akan berhenti di
// STOP_PENDING. IOCTL ini membuat sc stop bisa benar-benar meng-unload driver.
internal static class Ext4DriverControl
{
    // CTL_CODE(FILE_DEVICE_DISK_FILE_SYSTEM=0x8, 0x800, METHOD_BUFFERED=0,
    //          FILE_WRITE_ACCESS=2)
    private const uint PrepareUnloadIoctl = 0x0008A000;

    private const uint GenericRead = 0x80000000;
    private const uint GenericWrite = 0x40000000;
    private const uint FileShareRead = 0x00000001;
    private const uint FileShareWrite = 0x00000002;
    private const uint OpenExisting = 3;

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern SafeFileHandle CreateFile(
        string fileName,
        uint desiredAccess,
        uint shareMode,
        IntPtr securityAttributes,
        uint creationDisposition,
        uint flagsAndAttributes,
        IntPtr templateFile);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool DeviceIoControl(
        SafeFileHandle device,
        uint ioControlCode,
        IntPtr inBuffer,
        uint inBufferSize,
        IntPtr outBuffer,
        uint outBufferSize,
        out uint bytesReturned,
        IntPtr overlapped);

    public static bool TryPrepareUnload(out string error)
    {
        error = "";
        using (SafeFileHandle handle = CreateFile(
            @"\\.\ext4drv", GenericRead | GenericWrite,
            FileShareRead | FileShareWrite,
            IntPtr.Zero, OpenExisting, 0, IntPtr.Zero))
        {
            if (handle.IsInvalid)
            {
                error = Win32Message(Marshal.GetLastWin32Error());
                return false;
            }

            uint returned;
            if (!DeviceIoControl(handle, PrepareUnloadIoctl, IntPtr.Zero, 0,
                                 IntPtr.Zero, 0, out returned, IntPtr.Zero))
            {
                error = Win32Message(Marshal.GetLastWin32Error());
                return false;
            }
        }
        return true;
    }

    private static string Win32Message(int code)
    {
        return new Win32Exception(code).Message + " (" + code + ")";
    }
}
