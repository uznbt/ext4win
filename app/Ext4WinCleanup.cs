using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.ServiceProcess;
using System.Threading;
using Microsoft.Win32;

internal static class Program
{
    private const string ServiceName = "ext4drv";
    private const string AppName = "ext4win";

    private static int Main(string[] args)
    {
        if (args.Length == 0 ||
            !string.Equals(args[0], "uninstall", StringComparison.OrdinalIgnoreCase))
        {
            Log("Usage: Ext4WinCleanup.exe uninstall");
            return 2;
        }

        try
        {
            string[] mounted = MountedExt4Volumes();
            if (mounted.Length > 0)
            {
                Log("Masih ada volume ext4 ter-mount: " + string.Join(", ", mounted) +
                    ". Unmount dulu sebelum uninstall.");
                return 3;
            }

            StopControlApp();
            RemoveWritePolicy();

            if (!RemoveService())
            {
                Log("Service ext4drv tidak berhenti atau masih terdaftar.");
                return 4;
            }

            RemoveData();
            RemoveScriptRegistration();
            Log("Cleanup uninstall selesai.");
            return 0;
        }
        catch (Exception ex)
        {
            Log("Cleanup uninstall gagal: " + ex.Message);
            return 5;
        }
    }

    private static string[] MountedExt4Volumes()
    {
        List<string> found = new List<string>();
        try
        {
            foreach (DriveInfo drive in DriveInfo.GetDrives())
            {
                try
                {
                    if (drive.IsReady &&
                        string.Equals(drive.DriveFormat, "ext4",
                                      StringComparison.OrdinalIgnoreCase))
                    {
                        found.Add(drive.Name);
                    }
                }
                catch
                {
                    // Drive bisa hilang saat diperiksa; abaikan.
                }
            }
        }
        catch
        {
            // Enumerasi drive gagal; biarkan kosong dan lanjutkan.
        }
        return found.ToArray();
    }

    private static void StopControlApp()
    {
        foreach (Process process in Process.GetProcessesByName("Ext4WinControl"))
        {
            try
            {
                process.Kill();
                process.WaitForExit(5000);
            }
            catch
            {
                // Proses bisa berakhir saat diperiksa; abaikan.
            }
            finally
            {
                process.Dispose();
            }
        }
    }

    private static void RemoveWritePolicy()
    {
        RemovePolicyValues(@"SYSTEM\CurrentControlSet\Services\" + ServiceName);
        RemovePolicyValues(@"SYSTEM\CurrentControlSet\Services\" + ServiceName + @"\Parameters");
    }

    private static void RemovePolicyValues(string path)
    {
        using (RegistryKey key = Registry.LocalMachine.OpenSubKey(path, true))
        {
            if (key == null) return;
            key.DeleteValue("AllowWrite", false);
            key.DeleteValue("WriteVolumeUuid", false);
        }
    }

    private static bool RemoveService()
    {
        ServiceController service = FindService();
        if (service == null) return true;

        try
        {
            if (service.Status != ServiceControllerStatus.Stopped)
            {
                try
                {
                    service.Stop();
                }
                catch (InvalidOperationException)
                {
                    // Service mungkin sudah berhenti.
                }

                if (!WaitForStatus(service, ServiceControllerStatus.Stopped, 20))
                    return false;
            }
        }
        finally
        {
            service.Dispose();
        }

        RunProcess("sc.exe", "delete " + ServiceName, 20000);
        for (int i = 0; i < 40; i++)
        {
            ServiceController current = FindService();
            if (current == null) return true;
            current.Dispose();
            Thread.Sleep(500);
        }
        return false;
    }

    private static ServiceController FindService()
    {
        foreach (ServiceController service in ServiceController.GetServices())
        {
            if (string.Equals(service.ServiceName, ServiceName,
                              StringComparison.OrdinalIgnoreCase))
            {
                return service;
            }
            service.Dispose();
        }
        return null;
    }

    private static bool WaitForStatus(ServiceController service,
                                      ServiceControllerStatus status,
                                      int timeoutSeconds)
    {
        DateTime deadline = DateTime.UtcNow.AddSeconds(timeoutSeconds);
        while (DateTime.UtcNow < deadline)
        {
            try
            {
                service.Refresh();
                if (service.Status == status) return true;
            }
            catch (InvalidOperationException)
            {
                return true;
            }
            Thread.Sleep(300);
        }
        return false;
    }

    private static int RunProcess(string fileName, string arguments, int timeoutMs)
    {
        ProcessStartInfo startInfo = new ProcessStartInfo(fileName, arguments);
        startInfo.UseShellExecute = false;
        startInfo.CreateNoWindow = true;

        using (Process process = Process.Start(startInfo))
        {
            if (process == null) return -1;
            if (!process.WaitForExit(timeoutMs))
            {
                try
                {
                    process.Kill();
                }
                catch
                {
                    // Abaikan; proses mungkin sudah berakhir.
                }
                return -1;
            }
            return process.ExitCode;
        }
    }

    private static void RemoveData()
    {
        string programData = Environment.GetFolderPath(
            Environment.SpecialFolder.CommonApplicationData);
        DeleteDirectory(Path.Combine(programData, AppName));

        string commonPrograms = Environment.GetFolderPath(
            Environment.SpecialFolder.CommonPrograms);
        DeleteDirectory(Path.Combine(commonPrograms, AppName));

        string desktop = Environment.GetFolderPath(
            Environment.SpecialFolder.CommonDesktopDirectory);
        string shortcut = Path.Combine(desktop, "Ext4Win Control.lnk");
        if (File.Exists(shortcut)) File.Delete(shortcut);
    }

    private static void RemoveScriptRegistration()
    {
        try
        {
            Registry.LocalMachine.DeleteSubKeyTree(
                @"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\ext4win",
                false);
        }
        catch
        {
            // Entri script installer mungkin tidak ada; abaikan.
        }
    }

    private static void DeleteDirectory(string path)
    {
        if (Directory.Exists(path)) Directory.Delete(path, true);
    }

    private static void Log(string message)
    {
        try
        {
            string line = DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss",
                CultureInfo.InvariantCulture) + "  " + message + Environment.NewLine;
            string logPath = Path.Combine(
                Environment.GetFolderPath(Environment.SpecialFolder.CommonApplicationData),
                "ext4win-cleanup.log");
            File.AppendAllText(logPath, line);
        }
        catch
        {
            // Log tidak boleh menggagalkan uninstall.
        }
    }
}
