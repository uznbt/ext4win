// ext4win Setup - bootstrapper EXE untuk MSI ext4win.
//
// MSI dibundel sebagai resource "ext4win.msi". Saat dijalankan, EXE
// mengekstrak MSI ke folder temporer lalu menyerahkannya ke msiexec.
// Dengan begitu pengguna cukup mengunduh satu file EXE dan mendapatkan
// wizard instalasi Windows, bukan aplikasi portable yang langsung terbuka.

using System;
using System.Diagnostics;
using System.IO;
using System.Reflection;
using System.ServiceProcess;
using System.Windows.Forms;

namespace Ext4Win.Setup
{
    internal static class Program
    {
        [STAThread]
        private static int Main()
        {
            string msiPath = null;
            try
            {
                // Versi lama memasang service ext4win-broker yang menjalankan
                // EXE dari %ProgramData%\ext4win. Service itu mengunci file
                // sehingga uninstall MSI lama gagal. Bersihkan sebelum MSI
                // baru dijalankan agar upgrade dari versi lama tidak macet.
                CleanupLegacyBroker();
                StopProcesses("Ext4WinControl");
                if (!StopDriverService()) return 1;

                if (IsProcessRunning("Ext4WinBroker"))
                {
                    MessageBox.Show(
                        "Service lama ext4win-broker masih berjalan dan tidak bisa " +
                        "dihentikan otomatis.\n\nJalankan sebagai Administrator:\n" +
                        "  sc.exe stop ext4win-broker\n" +
                        "  sc.exe delete ext4win-broker\n" +
                        "  taskkill /f /im Ext4WinBroker.exe\n\n" +
                        "lalu jalankan setup ini lagi.",
                        "ext4win Setup", MessageBoxButtons.OK, MessageBoxIcon.Error);
                    return 1;
                }

                msiPath = Path.Combine(
                    Path.GetTempPath(),
                    "ext4win-setup-" + Guid.NewGuid().ToString("N") + ".msi");

                using (Stream source = Assembly.GetExecutingAssembly()
                    .GetManifestResourceStream("ext4win.msi"))
                {
                    if (source == null)
                    {
                        MessageBox.Show(
                            "Paket MSI tidak ditemukan di dalam setup EXE.",
                            "ext4win Setup", MessageBoxButtons.OK,
                            MessageBoxIcon.Error);
                        return 1;
                    }
                    using (FileStream destination = File.Create(msiPath))
                    {
                        source.CopyTo(destination);
                    }
                }

                ProcessStartInfo info = new ProcessStartInfo(
                    "msiexec.exe", "/i \"" + msiPath + "\"");
                info.UseShellExecute = false;

                using (Process process = Process.Start(info))
                {
                    process.WaitForExit();
                    return process.ExitCode;
                }
            }
            catch (Exception ex)
            {
                MessageBox.Show(
                    "Setup gagal dijalankan.\n\n" + ex.Message,
                    "ext4win Setup", MessageBoxButtons.OK,
                    MessageBoxIcon.Error);
                return 1;
            }
            finally
            {
                if (msiPath != null)
                {
                    try { File.Delete(msiPath); }
                    catch { }
                }
            }
        }

        private static void CleanupLegacyBroker()
        {
            ServiceController broker = FindService("ext4win-broker");
            if (broker != null)
            {
                try
                {
                    if (broker.Status != ServiceControllerStatus.Stopped)
                    {
                        try { broker.Stop(); }
                        catch (InvalidOperationException) { }
                        try
                        {
                            broker.WaitForStatus(ServiceControllerStatus.Stopped,
                                TimeSpan.FromSeconds(10));
                        }
                        catch (InvalidOperationException) { }
                    }
                }
                catch (InvalidOperationException)
                {
                    // Service hilang saat diperiksa; lanjutkan.
                }
                finally
                {
                    broker.Dispose();
                }
            }

            StopProcesses("Ext4WinBroker");
            RunProcess("sc.exe", "delete ext4win-broker");
        }

        // Cleanup versi lama memakai ServiceController yang tidak melihat
        // driver kernel. Hentikan ext4drv dari setup (berjalan elevated)
        // sebelum MSI agar file driver tidak terkunci saat uninstall lama.
        private static bool StopDriverService()
        {
            if (!DriverServiceExists()) return true;

            // Windows tidak memanggil DriverUnload selama driver filesystem
            // masih punya device object. Minta driver melepas control
            // device-nya dulu; setelah itu sc stop bisa mencapai unload.
            // Pada driver lama IOCTL ini gagal dan sc stop akan macet di
            // STOP_PENDING, sehingga pengguna diminta restart di bawah.
            string prepareError;
            Ext4DriverControl.TryPrepareUnload(out prepareError);

            RunProcess("sc.exe", "stop ext4drv");
            if (!WaitForDriverStopped(30))
            {
                MessageBox.Show(
                    "Driver ext4drv masih berjalan dan tidak bisa dihentikan.\n\n" +
                    "Unmount semua volume ext4 lewat ext4win Control, lalu " +
                    "jalankan setup ini lagi. Jika masih gagal, restart Windows " +
                    "dan jalankan setup sebelum membuka ext4win Control.",
                    "ext4win Setup", MessageBoxButtons.OK, MessageBoxIcon.Error);
                return false;
            }

            // Best-effort; aplikasi akan membuat service baru saat setup driver.
            RunProcess("sc.exe", "delete ext4drv");
            for (int i = 0; i < 20; i++)
            {
                if (!DriverServiceExists()) break;
                System.Threading.Thread.Sleep(250);
            }
            return true;
        }

        private static bool DriverServiceExists()
        {
            ProcessResult result = RunProcessCapture("sc.exe", "query ext4drv");
            if (result.ExitCode == 0) return true;
            if (result.Output.IndexOf("1060", StringComparison.Ordinal) >= 0)
                return false;
            return true;
        }

        private static bool WaitForDriverStopped(int timeoutSeconds)
        {
            DateTime deadline = DateTime.UtcNow.AddSeconds(timeoutSeconds);
            while (DateTime.UtcNow < deadline)
            {
                ProcessResult result = RunProcessCapture("sc.exe", "query ext4drv");
                if (result.ExitCode != 0 &&
                    result.Output.IndexOf("1060", StringComparison.Ordinal) >= 0)
                    return true;

                if (ParseServiceState(result.Output) == 1) return true;
                System.Threading.Thread.Sleep(500);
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
            return int.TryParse(output.Substring(start, position - start), out state)
                ? state : -1;
        }

        private static ProcessResult RunProcessCapture(string fileName, string arguments)
        {
            ProcessResult result = new ProcessResult();
            try
            {
                ProcessStartInfo info = new ProcessStartInfo(fileName, arguments);
                info.UseShellExecute = false;
                info.CreateNoWindow = true;
                info.RedirectStandardOutput = true;
                info.RedirectStandardError = true;
                using (Process process = Process.Start(info))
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

        private static void StopProcesses(string name)
        {
            foreach (Process process in Process.GetProcessesByName(name))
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

        private static bool IsProcessRunning(string name)
        {
            Process[] processes = Process.GetProcessesByName(name);
            try
            {
                return processes.Length > 0;
            }
            finally
            {
                foreach (Process process in processes) process.Dispose();
            }
        }

        private static void RunProcess(string fileName, string arguments)
        {
            try
            {
                ProcessStartInfo info = new ProcessStartInfo(fileName, arguments);
                info.UseShellExecute = false;
                info.CreateNoWindow = true;
                using (Process process = Process.Start(info))
                {
                    if (process != null) process.WaitForExit(20000);
                }
            }
            catch
            {
                // Cleanup legacy bersifat best-effort.
            }
        }
    }
}
