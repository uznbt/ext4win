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
