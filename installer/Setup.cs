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
    }
}
