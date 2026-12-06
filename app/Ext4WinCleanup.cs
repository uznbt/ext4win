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
    private const string BrokerServiceName = "ext4win-broker";
    private const string BrokerProcessName = "Ext4WinBroker";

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
            RemoveLegacyBroker();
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
        StopProcesses("Ext4WinControl");
    }

    private static void StopProcesses(string processName)
    {
        foreach (Process process in Process.GetProcessesByName(processName))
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

    // Versi lama memakai service ext4win-broker yang menjalankan EXE dari
    // %ProgramData%\ext4win. Hentikan dan hapus dulu supaya folder data bisa
    // dihapus saat uninstall.
    private static void RemoveLegacyBroker()
    {
        ServiceController broker = FindService(BrokerServiceName);
        if (broker != null)
        {
            try
            {
                if (broker.Status != ServiceControllerStatus.Stopped)
                {
                    try
                    {
                        broker.Stop();
                    }
                    catch (InvalidOperationException)
                    {
                        // Service mungkin sudah berhenti/marked for deletion.
                    }
                    WaitForStatus(broker, ServiceControllerStatus.Stopped, 10);
                }
            }
            catch (InvalidOperationException)
            {
                // Service bisa hilang saat diperiksa; lanjutkan cleanup.
            }
            finally
            {
                broker.Dispose();
            }
        }

        StopProcesses(BrokerProcessName);
        RunProcess("sc.exe", "delete " + BrokerServiceName, 20000);

        for (int i = 0; i < 20; i++)
        {
            ServiceController current = FindService(BrokerServiceName);
            if (current == null) break;
            current.Dispose();
            StopProcesses(BrokerProcessName);
            Thread.Sleep(250);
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

    // ServiceController.GetServices() hanya mengembalikan service Win32,
    // bukan driver kernel (ext4drv bertipe filesys). Karena itu service
    // driver harus diperiksa dan dihentikan lewat sc.exe; kalau memakai
    // ServiceController, file ext4drv.sys masih terkunci saat dihapus.
    private static bool RemoveService()
    {
        if (!DriverServiceExists()) return true;

        // Lepas control device driver lebih dulu agar sc stop bisa memanggil
        // DriverUnload. Tanpa ini driver filesystem tetap STOP_PENDING.
        string prepareError;
        if (!Ext4DriverControl.TryPrepareUnload(out prepareError))
        {
            Log("Prepare unload driver gagal (lanjut sc stop): " + prepareError);
        }

        int stop = RunProcess("sc.exe", "stop " + ServiceName, 30000);
        if (!WaitForDriverState(1, 30))
        {
            if (!DriverServiceExists()) return true;
            Log("Service " + ServiceName + " tidak berhenti (sc stop exit " +
                stop.ToString(CultureInfo.InvariantCulture) + ").");
            return false;
        }

        RunProcess("sc.exe", "delete " + ServiceName, 20000);
        for (int i = 0; i < 40; i++)
        {
            if (!DriverServiceExists()) return true;
            Thread.Sleep(250);
        }
        Log("Service " + ServiceName + " masih terdaftar setelah sc delete.");
        return false;
    }

    private static bool DriverServiceExists()
    {
        ProcessResult result = RunProcessCapture("sc.exe", "query " + ServiceName);
        if (result.ExitCode == 0) return true;
        if (result.Output.IndexOf("1060", StringComparison.Ordinal) >= 0)
            return false;
        // Access denied atau error lain: anggap masih ada agar cleanup
        // tidak menghapus file driver yang kemungkinan masih terkunci.
        return true;
    }

    private static bool WaitForDriverState(int wantedState, int timeoutSeconds)
    {
        DateTime deadline = DateTime.UtcNow.AddSeconds(timeoutSeconds);
        while (DateTime.UtcNow < deadline)
        {
            ProcessResult result = RunProcessCapture("sc.exe", "query " + ServiceName);
            if (result.ExitCode != 0 &&
                result.Output.IndexOf("1060", StringComparison.Ordinal) >= 0)
                return true;

            int state = ParseServiceState(result.Output);
            if (state == wantedState) return true;
            Thread.Sleep(500);
        }
        return false;
    }

    private static int ParseServiceState(string output)
    {
        if (output == null) return -1;
        int index = output.IndexOf("STATE", StringComparison.OrdinalIgnoreCase);
        if (index < 0) return -1;
        int colon = output.IndexOf(':', index);
        if (colon < 0) return -1;

        int position = colon + 1;
        while (position < output.Length && char.IsWhiteSpace(output[position]))
            position++;
        int start = position;
        while (position < output.Length && char.IsDigit(output[position]))
            position++;
        if (position == start) return -1;

        int state;
        return int.TryParse(output.Substring(start, position - start),
                            NumberStyles.Integer, CultureInfo.InvariantCulture,
                            out state) ? state : -1;
    }

    private static ProcessResult RunProcessCapture(string fileName, string arguments)
    {
        ProcessResult result = new ProcessResult();
        try
        {
            ProcessStartInfo startInfo = new ProcessStartInfo(fileName, arguments);
            startInfo.UseShellExecute = false;
            startInfo.CreateNoWindow = true;
            startInfo.RedirectStandardOutput = true;
            startInfo.RedirectStandardError = true;

            using (Process process = Process.Start(startInfo))
            {
                if (process == null)
                {
                    result.ExitCode = -1;
                    return result;
                }
                if (!process.WaitForExit(20000))
                {
                    try { process.Kill(); }
                    catch { }
                    result.ExitCode = -1;
                    return result;
                }
                result.ExitCode = process.ExitCode;
                result.Output = (process.StandardOutput.ReadToEnd() + " " +
                                 process.StandardError.ReadToEnd()).Trim();
            }
        }
        catch (Exception ex)
        {
            result.ExitCode = -1;
            result.Output = ex.Message;
        }
        return result;
    }

    private sealed class ProcessResult
    {
        public int ExitCode;
        public string Output = "";
    }

    private static ServiceController FindService(string name)
    {
        foreach (ServiceController service in ServiceController.GetServices())
        {
            if (string.Equals(service.ServiceName, name,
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
        if (!Directory.Exists(path)) return;

        for (int attempt = 0; attempt < 5; attempt++)
        {
            try
            {
                Directory.Delete(path, true);
                return;
            }
            catch (IOException)
            {
                if (attempt == 4) throw;
            }
            catch (UnauthorizedAccessException)
            {
                if (attempt == 4) throw;
            }
            Thread.Sleep(500);
        }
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
