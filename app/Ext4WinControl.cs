// ext4win Control - panel kontrol GUI untuk driver filesystem ext4drv.
//
// Aplikasi ini hanya mengatur permukaan kontrol Windows yang sudah ada:
//   - service driver (sc.exe / ServiceController),
//   - mount point volume (mountvol.exe),
//   - policy tulis di registry service ext4drv,
//   - pembacaan superblock ext4 untuk menampilkan UUID volume.
//
// Tidak ada IOCTL khusus: driver tetap filesystem driver biasa. Semua aksi
// yang mengubah sistem memerlukan Administrator (manifest requireAdministrator).
//
// Build: lihat app/build-app.ps1. Target: .NET Framework 4.x, C# 5.

using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.Drawing;
using System.Globalization;
using System.IO;
using System.Management;
using System.Runtime.InteropServices;
using System.Security.Principal;
using System.ServiceProcess;
using System.Text;
using System.Text.RegularExpressions;
using System.Windows.Forms;
using Microsoft.Win32;
using Microsoft.Win32.SafeHandles;

namespace Ext4Win.Control
{
    internal static class Program
    {
        [STAThread]
        private static void Main()
        {
            Application.EnableVisualStyles();
            Application.SetCompatibleTextRenderingDefault(false);
            Application.SetUnhandledExceptionMode(UnhandledExceptionMode.CatchException);
            Application.ThreadException += delegate(object sender, System.Threading.ThreadExceptionEventArgs e)
            {
                MessageBox.Show(e.Exception.ToString(), "ext4win Control - error",
                    MessageBoxButtons.OK, MessageBoxIcon.Error);
            };
            AppDomain.CurrentDomain.UnhandledException += delegate(object sender, UnhandledExceptionEventArgs e)
            {
                MessageBox.Show(Convert.ToString(e.ExceptionObject), "ext4win Control - error",
                    MessageBoxButtons.OK, MessageBoxIcon.Error);
            };

            if (!IsAdministrator())
            {
                MessageBox.Show("Jalankan aplikasi ini sebagai Administrator.",
                    "ext4win Control", MessageBoxButtons.OK, MessageBoxIcon.Warning);
                return;
            }

            Application.Run(new MainForm());
        }

        private static bool IsAdministrator()
        {
            using (WindowsIdentity identity = WindowsIdentity.GetCurrent())
            {
                WindowsPrincipal principal = new WindowsPrincipal(identity);
                return principal.IsInRole(WindowsBuiltInRole.Administrator);
            }
        }
    }

    internal sealed class MainForm : Form
    {
        private const string ServiceName = "ext4drv";
        private const string ServiceKeyPath = @"SYSTEM\CurrentControlSet\Services\ext4drv";
        private const string LiveUuid = "d61889ca48a14a0eb367f3bb4c68814b";
        private const string ZeroUuid = "00000000000000000000000000000000";

        private static readonly string DataDir = Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.CommonApplicationData),
            "ext4win");

        private TabControl _tabs;
        private Label _statusLabel;
        private TextBox _driverPath;
        private Label _serviceStateLabel;
        private Label _testSigningLabel;
        private Label _imagePathLabel;
        private Label _policyLabel;
        private ListView _volumeList;
        private ComboBox _letterCombo;
        private Label _mountInfo;
        private CheckBox _allowWrite;
        private CheckBox _writeAck;
        private TextBox _uuidBox;
        private Label _policyCurrent;
        private TextBox _log;

        private List<VolumeInfo> _volumes = new List<VolumeInfo>();
        private string _autoUuid = "";
        private bool _loadingPolicy;
        private bool _updatingVolumes;
        private bool _busy;
        private bool _setupPrompted;

        public MainForm()
        {
            Text = "ext4win Control";
            StartPosition = FormStartPosition.CenterScreen;
            MinimumSize = new Size(900, 640);
            Size = new Size(1040, 760);
            Font = new Font("Segoe UI", 9F, FontStyle.Regular, GraphicsUnit.Point);
            AutoScaleMode = AutoScaleMode.Font;
            BuildUi();
            Shown += delegate { RefreshAll(); OfferFirstRunSetup(); };
            FormClosing += MainFormClosing;
        }

        // ------------------------------------------------------------- UI

        private void BuildUi()
        {
            TableLayoutPanel root = new TableLayoutPanel();
            root.Dock = DockStyle.Fill;
            root.ColumnCount = 1;
            root.RowCount = 3;
            root.RowStyles.Add(new RowStyle(SizeType.Absolute, 54F));
            root.RowStyles.Add(new RowStyle(SizeType.Percent, 100F));
            root.RowStyles.Add(new RowStyle(SizeType.Absolute, 26F));
            Controls.Add(root);

            Label banner = new Label();
            banner.Dock = DockStyle.Fill;
            banner.BackColor = Color.FromArgb(150, 28, 28);
            banner.ForeColor = Color.White;
            banner.TextAlign = ContentAlignment.MiddleLeft;
            banner.Padding = new Padding(12, 0, 12, 0);
            banner.Text = "PERINGATAN: driver eksperimental. Gunakan hanya pada VHD/partisi uji. " +
                           "Mode tulis default OFF. Jangan pernah mengarahkan WriteVolumeUuid " +
                           "ke partisi Linux live.";
            root.Controls.Add(banner, 0, 0);

            _tabs = new TabControl();
            _tabs.Dock = DockStyle.Fill;
            _tabs.TabPages.Add(BuildStatusTab());
            _tabs.TabPages.Add(BuildMountTab());
            _tabs.TabPages.Add(BuildWriteTab());
            _tabs.TabPages.Add(BuildLogTab());
            root.Controls.Add(_tabs, 0, 1);

            Panel statusPanel = new Panel();
            statusPanel.Dock = DockStyle.Fill;
            statusPanel.BorderStyle = BorderStyle.Fixed3D;
            _statusLabel = new Label();
            _statusLabel.Dock = DockStyle.Fill;
            _statusLabel.TextAlign = ContentAlignment.MiddleLeft;
            _statusLabel.Padding = new Padding(8, 0, 0, 0);
            _statusLabel.Text = "Siap.";
            statusPanel.Controls.Add(_statusLabel);
            root.Controls.Add(statusPanel, 0, 2);
        }

        private TabPage BuildStatusTab()
        {
            TabPage page = new TabPage("Status");
            Panel panel = new Panel();
            panel.Dock = DockStyle.Fill;
            panel.AutoScroll = true;
            page.Controls.Add(panel);

            GroupBox service = new GroupBox();
            service.Text = "Service driver ext4drv";
            service.Location = new Point(12, 12);
            service.Size = new Size(980, 190);
            service.Anchor = AnchorStyles.Top | AnchorStyles.Left | AnchorStyles.Right;
            panel.Controls.Add(service);

            service.Controls.Add(MakeLabel("File .sys:", 15, 30, 80));
            _driverPath = new TextBox();
            _driverPath.Location = new Point(100, 27);
            _driverPath.Size = new Size(650, 23);
            _driverPath.Anchor = AnchorStyles.Top | AnchorStyles.Left | AnchorStyles.Right;
            service.Controls.Add(_driverPath);

            Button browse = MakeButton("Pilih...", 760, 25, 80, BrowseDriver);
            browse.Anchor = AnchorStyles.Top | AnchorStyles.Right;
            service.Controls.Add(browse);

            service.Controls.Add(MakeButton("Setup Otomatis", 15, 65, 130, AutomaticSetup));
            service.Controls.Add(MakeButton("Install / Update", 155, 65, 135, InstallDriver));
            service.Controls.Add(MakeButton("Start", 300, 65, 80, StartDriver));
            service.Controls.Add(MakeButton("Stop", 390, 65, 80, StopDriver));
            service.Controls.Add(MakeButton("Refresh", 480, 65, 80, RefreshStatusClick));
            service.Controls.Add(MakeButton("Sertifikat uji...", 570, 65, 120, InstallCertificate));
            service.Controls.Add(MakeButton("Uninstall driver", 700, 65, 120, UninstallDriver));

            _serviceStateLabel = MakeValueLabel(service, "Status:", 15, 108);
            _testSigningLabel = MakeValueLabel(service, "Test signing:", 15, 130);
            _imagePathLabel = MakeValueLabel(service, "ImagePath:", 15, 152);
            _policyLabel = MakeValueLabel(service, "Policy tulis:", 520, 108);
            _policyLabel.Width = 340;

            GroupBox guide = new GroupBox();
            guide.Text = "Alur pemakaian";
            guide.Location = new Point(12, 215);
            guide.Size = new Size(980, 330);
            guide.Anchor = AnchorStyles.Top | AnchorStyles.Bottom | AnchorStyles.Left | AnchorStyles.Right;
            panel.Controls.Add(guide);

            TextBox guideText = new TextBox();
            guideText.Multiline = true;
            guideText.ReadOnly = true;
            guideText.ScrollBars = ScrollBars.Vertical;
            guideText.BorderStyle = BorderStyle.None;
            guideText.BackColor = SystemColors.Window;
            guideText.Location = new Point(15, 25);
            guideText.Size = new Size(950, 290);
            guideText.Anchor = AnchorStyles.Top | AnchorStyles.Bottom | AnchorStyles.Left | AnchorStyles.Right;
            guideText.Text =
                "1. Pilih ext4drv.sys hasil build WDK, lalu klik Setup Otomatis." + Environment.NewLine +
                "   Setup menawarkan test signing, mengimpor sertifikat uji, menyalin" + Environment.NewLine +
                "   driver ke " + Path.Combine(DataDir, "driver") + ", dan membuat" + Environment.NewLine +
                "   service filesystem ext4drv. Reboot bila test signing baru aktif." + Environment.NewLine + Environment.NewLine +
                "2. Tombol Install / Update dan Sertifikat uji... tersedia untuk langkah" + Environment.NewLine +
                "   manual. Hanya lakukan pada VM/komputer uji." + Environment.NewLine + Environment.NewLine +
                "3. Buka tab Mount, klik Scan ext4, pilih volume, lalu Mount." + Environment.NewLine +
                "   Mode baca/tulis ditentukan policy, bukan tombol mount." + Environment.NewLine + Environment.NewLine +
                "4. Mode tulis default OFF. Aktifkan hanya di tab Tulis, dengan UUID" + Environment.NewLine +
                "   VHD/partisi uji yang disposable. Unmount/remount setelah mengubah policy." + Environment.NewLine + Environment.NewLine +
                "5. UUID partisi Linux live " + LiveUuid + Environment.NewLine +
                "   dilindungi dan tidak bisa dipakai untuk mode tulis dari aplikasi ini." + Environment.NewLine + Environment.NewLine +
                "6. Uninstall penuh: Settings > Apps > Installed apps > ext4win Control." + Environment.NewLine +
                "   Tombol Uninstall driver di tab Status hanya melepas service dan file driver." + Environment.NewLine + Environment.NewLine +
                "7. Selalu backup. Driver ini belum divalidasi runtime kernel; lihat" + Environment.NewLine +
                "   docs/VALIDATION.md dan driver/README.md.";
            guide.Controls.Add(guideText);

            return page;
        }

        private TabPage BuildMountTab()
        {
            TabPage page = new TabPage("Mount");
            TableLayoutPanel layout = new TableLayoutPanel();
            layout.Dock = DockStyle.Fill;
            layout.ColumnCount = 1;
            layout.RowCount = 2;
            layout.RowStyles.Add(new RowStyle(SizeType.Percent, 100F));
            layout.RowStyles.Add(new RowStyle(SizeType.Absolute, 120F));
            page.Controls.Add(layout);

            _volumeList = new ListView();
            _volumeList.Dock = DockStyle.Fill;
            _volumeList.View = View.Details;
            _volumeList.FullRowSelect = true;
            _volumeList.GridLines = true;
            _volumeList.HideSelection = false;
            _volumeList.MultiSelect = false;
            _volumeList.Columns.Add("Drive", 55);
            _volumeList.Columns.Add("Label", 150);
            _volumeList.Columns.Add("FS", 90);
            _volumeList.Columns.Add("Ukuran", 90);
            _volumeList.Columns.Add("UUID", 290);
            _volumeList.Columns.Add("Device", 360);
            _volumeList.SelectedIndexChanged += VolumeSelected;
            layout.Controls.Add(_volumeList, 0, 0);

            Panel bottom = new Panel();
            bottom.Dock = DockStyle.Fill;
            layout.Controls.Add(bottom, 0, 1);

            bottom.Controls.Add(MakeLabel("Drive letter:", 12, 18, 90));
            _letterCombo = new ComboBox();
            _letterCombo.Location = new Point(105, 15);
            _letterCombo.Size = new Size(70, 23);
            _letterCombo.DropDownStyle = ComboBoxStyle.DropDownList;
            bottom.Controls.Add(_letterCombo);

            bottom.Controls.Add(MakeButton("Mount", 190, 12, 90, MountVolume));
            bottom.Controls.Add(MakeButton("Unmount", 290, 12, 90, UnmountVolume));
            bottom.Controls.Add(MakeButton("Explorer", 390, 12, 90, OpenVolume));
            bottom.Controls.Add(MakeButton("Refresh", 490, 12, 90, RefreshVolumesClick));
            bottom.Controls.Add(MakeButton("Scan ext4", 590, 12, 100, ScanVolumesClick));

            _mountInfo = MakeLabel("", 12, 55, 940);
            _mountInfo.Height = 50;
            _mountInfo.AutoEllipsis = false;
            bottom.Controls.Add(_mountInfo);

            return page;
        }

        private TabPage BuildWriteTab()
        {
            TabPage page = new TabPage("Tulis");
            Panel panel = new Panel();
            panel.Dock = DockStyle.Fill;
            panel.AutoScroll = true;
            page.Controls.Add(panel);

            Label warning = new Label();
            warning.Location = new Point(12, 12);
            warning.Size = new Size(980, 52);
            warning.Anchor = AnchorStyles.Top | AnchorStyles.Left | AnchorStyles.Right;
            warning.ForeColor = Color.DarkRed;
            warning.Font = new Font(Font, FontStyle.Bold);
            warning.Text = "Mode tulis hanya untuk VHD/partisi uji yang disposable. " +
                           "Jangan gunakan pada partisi Linux live. Driver membaca policy " +
                           "saat mount, jadi unmount/remount diperlukan setelah perubahan.";
            panel.Controls.Add(warning);

            GroupBox group = new GroupBox();
            group.Text = "Kebijakan tulis driver (registry service ext4drv)";
            group.Location = new Point(12, 72);
            group.Size = new Size(980, 360);
            group.Anchor = AnchorStyles.Top | AnchorStyles.Left | AnchorStyles.Right;
            panel.Controls.Add(group);

            _allowWrite = new CheckBox();
            _allowWrite.Location = new Point(20, 30);
            _allowWrite.Size = new Size(800, 24);
            _allowWrite.Text = "AllowWrite = 1 (izinkan tulis hanya untuk UUID di bawah)";
            _allowWrite.CheckedChanged += PolicyCheckChanged;
            group.Controls.Add(_allowWrite);

            group.Controls.Add(MakeLabel("WriteVolumeUuid:", 20, 70, 130));
            _uuidBox = new TextBox();
            _uuidBox.Location = new Point(155, 67);
            _uuidBox.Size = new Size(560, 23);
            _uuidBox.Anchor = AnchorStyles.Top | AnchorStyles.Left | AnchorStyles.Right;
            group.Controls.Add(_uuidBox);

            Button useSelected = MakeButton("Ambil dari volume terpilih", 730, 65, 220, UseSelectedUuid);
            useSelected.Anchor = AnchorStyles.Top | AnchorStyles.Right;
            group.Controls.Add(useSelected);

            _writeAck = new CheckBox();
            _writeAck.Location = new Point(20, 105);
            _writeAck.Size = new Size(900, 24);
            _writeAck.Text = "Saya sudah backup dan memahami risikonya (hanya VHD/partisi uji).";
            group.Controls.Add(_writeAck);

            group.Controls.Add(MakeButton("Terapkan", 20, 145, 110, ApplyPolicy));
            group.Controls.Add(MakeButton("Cabut izin tulis", 140, 145, 130, RevokePolicy));

            _policyCurrent = MakeLabel("", 20, 190, 930);
            _policyCurrent.Height = 42;
            group.Controls.Add(_policyCurrent);

            Label notes = MakeLabel(
                "Catatan: UUID terisi otomatis saat volume ext4 dipilih di tab Mount; " +
                "tombol di atas bisa mengisi ulang. UUID menerima format 32 hex, " +
                "bertanda hubung, atau {braces}. Nilai disimpan di " +
                "HKLM\\SYSTEM\\CurrentControlSet\\Services\\ext4drv. Driver juga membaca " +
                "subkey Parameters; aplikasi menghapus nilai di sana agar tidak ada " +
                "policy lama yang menimpa.",
                20, 240, 930);
            notes.Height = 60;
            group.Controls.Add(notes);

            return page;
        }

        private TabPage BuildLogTab()
        {
            TabPage page = new TabPage("Log");
            TableLayoutPanel layout = new TableLayoutPanel();
            layout.Dock = DockStyle.Fill;
            layout.ColumnCount = 1;
            layout.RowCount = 2;
            layout.RowStyles.Add(new RowStyle(SizeType.Percent, 100F));
            layout.RowStyles.Add(new RowStyle(SizeType.Absolute, 42F));
            page.Controls.Add(layout);

            _log = new TextBox();
            _log.Dock = DockStyle.Fill;
            _log.Multiline = true;
            _log.ReadOnly = true;
            _log.ScrollBars = ScrollBars.Both;
            _log.WordWrap = false;
            _log.BackColor = Color.White;
            _log.Font = new Font("Consolas", 9F, FontStyle.Regular, GraphicsUnit.Point);
            layout.Controls.Add(_log, 0, 0);

            Panel bottom = new Panel();
            bottom.Dock = DockStyle.Fill;
            bottom.Controls.Add(MakeButton("Bersihkan log", 12, 7, 120, ClearLog));
            layout.Controls.Add(bottom, 0, 1);

            return page;
        }

        private static Label MakeLabel(string text, int x, int y, int width)
        {
            Label label = new Label();
            label.Text = text;
            label.Location = new Point(x, y);
            label.Size = new Size(width, 18);
            label.AutoEllipsis = true;
            return label;
        }

        private static Label MakeValueLabel(System.Windows.Forms.Control parent, string caption, int x, int y)
        {
            Label cap = MakeLabel(caption, x, y, 105);
            cap.Font = new Font(cap.Font, FontStyle.Bold);
            parent.Controls.Add(cap);
            Label value = MakeLabel("", x + 110, y, 700);
            parent.Controls.Add(value);
            return value;
        }

        private static Button MakeButton(string text, int x, int y, int width, EventHandler handler)
        {
            Button button = new Button();
            button.Text = text;
            button.Location = new Point(x, y);
            button.Size = new Size(width, 28);
            button.Click += handler;
            return button;
        }

        // --------------------------------------------------------- lifecycle

        private void MainFormClosing(object sender, FormClosingEventArgs e)
        {
            if (_busy)
            {
                e.Cancel = true;
                MessageBox.Show("Tunggu operasi yang sedang berjalan selesai.",
                    "ext4win Control", MessageBoxButtons.OK, MessageBoxIcon.Information);
            }
        }

        private void RefreshAll()
        {
            if (_busy) return;
            if (_driverPath.Text.Length == 0)
            {
                string path = FindDefaultDriverPath();
                if (path.Length > 0) _driverPath.Text = path;
            }
            RefreshServiceStatus();
            RefreshPolicy();
            RefreshVolumes(false);
        }

        private void RefreshStatusClick(object sender, EventArgs e)
        {
            RefreshAll();
        }

        // EXE portable dari rilis tidak punya folder driver di sebelahnya.
        // Driver dibundel sebagai resource; tawarkan setup sekali agar
        // pengguna tidak berakhir di panel kosong tanpa ext4drv.sys.
        private void OfferFirstRunSetup()
        {
            if (_setupPrompted || _busy) return;
            _setupPrompted = true;
            if (ServiceExists()) return;

            string source = _driverPath.Text.Trim();
            if (source.Length == 0 || !File.Exists(source))
            {
                SetStatus("Driver ext4drv belum terpasang dan file .sys tidak ditemukan.");
                return;
            }
            if (SetupPromptDisabled()) return;

            DialogResult answer = MessageBox.Show(
                "Driver ext4drv belum terpasang.\n\n" +
                "File driver sudah tersedia di aplikasi ini:\n" + source + "\n\n" +
                "Jalankan Setup Otomatis sekarang?\n\n" +
                "Setup akan mengaktifkan test signing bila perlu (perlu reboot), " +
                "mengimpor sertifikat uji, menyalin driver ke " +
                Path.Combine(DataDir, "driver") +
                ", dan membuat service ext4drv.\n\n" +
                "Hanya lakukan pada VM/komputer uji.",
                "Setup ext4win", MessageBoxButtons.YesNo, MessageBoxIcon.Question);
            if (answer == DialogResult.Yes)
            {
                AutomaticSetup(null, EventArgs.Empty);
            }
            else
            {
                DisableSetupPrompt();
                SetStatus("Driver belum terpasang. Klik Setup Otomatis di tab Status kapan saja.");
            }
        }

        private static bool SetupPromptDisabled()
        {
            try
            {
                using (RegistryKey key = Registry.LocalMachine.OpenSubKey(
                    @"Software\ext4win\Control"))
                {
                    if (key == null) return false;
                    object value = key.GetValue("SkipSetupPrompt");
                    return value is int && (int)value != 0;
                }
            }
            catch
            {
                return false;
            }
        }

        private static void DisableSetupPrompt()
        {
            try
            {
                using (RegistryKey key = Registry.LocalMachine.CreateSubKey(
                    @"Software\ext4win\Control"))
                {
                    if (key != null)
                        key.SetValue("SkipSetupPrompt", 1, RegistryValueKind.DWord);
                }
            }
            catch
            {
                // Preferensi opsional; jangan gagalkan aplikasi.
            }
        }

        // ------------------------------------------------------------ service

        private void RefreshServiceStatus()
        {
            string state = GetServiceState();
            _serviceStateLabel.Text = state;
            _serviceStateLabel.ForeColor = state == "Running" ? Color.DarkGreen : Color.DarkRed;

            bool? testSigning = TestSigningEnabled();
            if (testSigning == null)
            {
                _testSigningLabel.Text = "tidak diketahui (bcdedit gagal)";
                _testSigningLabel.ForeColor = Color.DarkOrange;
            }
            else if (testSigning.Value)
            {
                _testSigningLabel.Text = "aktif";
                _testSigningLabel.ForeColor = Color.DarkGreen;
            }
            else
            {
                _testSigningLabel.Text = "TIDAK aktif - driver uji tidak bisa dimuat";
                _testSigningLabel.ForeColor = Color.DarkRed;
            }

            string imagePath = GetServiceImagePath();
            _imagePathLabel.Text = imagePath.Length == 0 ? "(belum terpasang)" : imagePath;

            PolicyInfo policy = ReadPolicy();
            UpdatePolicyLabel(policy);

            string policyUuid = NormalizeUuid(policy.Uuid);
            if (!(policy.Allow &&
                  (policyUuid == LiveUuid || policyUuid == ZeroUuid)))
            {
                SetStatus("Service ext4drv: " + state);
            }
        }

        private void InstallDriver(object sender, EventArgs e)
        {
            if (_busy) return;
            string source = _driverPath.Text.Trim();
            if (source.Length == 0 || !File.Exists(source))
            {
                MessageBox.Show("File .sys tidak ditemukan. Pilih ext4drv.sys hasil build WDK.",
                    "ext4win Control", MessageBoxButtons.OK, MessageBoxIcon.Warning);
                return;
            }

            bool? testSigning = TestSigningEnabled();
            if (testSigning == false)
            {
                DialogResult cont = MessageBox.Show(
                    "Test signing tidak aktif. Driver uji yang ditandatangani dengan sertifikat " +
                    "test tidak akan bisa dimuat.\n\nAktifkan dengan:\n" +
                    "  bcdedit /set testsigning on\nlalu reboot.\n\nTetap install service?",
                    "Test signing tidak aktif", MessageBoxButtons.YesNo, MessageBoxIcon.Warning);
                if (cont != DialogResult.Yes) return;
            }

            string mounted = MountedExt4Letters();
            if (mounted.Length > 0)
            {
                ShowError("Masih ada volume ext4 ter-mount (" + mounted + "). " +
                          "Unmount dulu sebelum install/update driver.");
                return;
            }

            DialogResult confirm = MessageBox.Show(
                "Install/update service ext4drv dari:\n" + source +
                "\n\nDriver yang sedang berjalan akan dihentikan. " +
                "Pastikan semua volume ext4 sudah di-unmount.\n\nLanjutkan?",
                "Install driver", MessageBoxButtons.YesNo, MessageBoxIcon.Question);
            if (confirm != DialogResult.Yes) return;

            RunInstall(source, true, FindCertificatePath());
        }

        private void AutomaticSetup(object sender, EventArgs e)
        {
            if (_busy) return;
            string source = _driverPath.Text.Trim();
            if (source.Length == 0 || !File.Exists(source))
            {
                MessageBox.Show("File .sys tidak ditemukan. Pilih ext4drv.sys hasil build WDK.",
                    "ext4win Control", MessageBoxButtons.OK, MessageBoxIcon.Warning);
                return;
            }

            string mounted = MountedExt4Letters();
            if (mounted.Length > 0)
            {
                ShowError("Masih ada volume ext4 ter-mount (" + mounted + "). " +
                          "Unmount dulu sebelum setup driver.");
                return;
            }

            DialogResult confirm = MessageBox.Show(
                "Setup otomatis akan:\n" +
                "- mengaktifkan test signing bila belum aktif (perlu reboot),\n" +
                "- mengimpor sertifikat uji ke LocalMachine\\Root dan TrustedPublisher,\n" +
                "- menyalin driver dan membuat service ext4drv.\n\n" +
                "Hanya untuk VM/komputer uji. Lanjutkan?",
                "Setup otomatis", MessageBoxButtons.YesNo, MessageBoxIcon.Warning);
            if (confirm != DialogResult.Yes) return;

            string certificate = FindCertificatePath();
            if (certificate.Length == 0 || !File.Exists(certificate))
            {
                using (OpenFileDialog dialog = new OpenFileDialog())
                {
                    dialog.Title = "Pilih sertifikat uji ext4drv.cer";
                    dialog.Filter = "Sertifikat (*.cer)|*.cer|Semua file (*.*)|*.*";
                    if (dialog.ShowDialog(this) != DialogResult.OK) return;
                    certificate = dialog.FileName;
                }
            }

            bool testSigningChanged = false;
            bool? testSigning = TestSigningEnabled();
            if (testSigning == false)
            {
                DialogResult enable = MessageBox.Show(
                    "Test signing belum aktif. Aktifkan sekarang?\n\n" +
                    "Windows harus di-reboot sebelum driver bisa dimuat. " +
                    "Jangan lakukan pada mesin produksi.",
                    "Aktifkan test signing", MessageBoxButtons.YesNo, MessageBoxIcon.Warning);
                if (enable != DialogResult.Yes)
                {
                    ShowError("Setup dibatalkan: test signing belum aktif.");
                    return;
                }

                ProcessResult bcd = RunProcess("bcdedit.exe", "/set testsigning on", 20000);
                Log("bcdedit testsigning: " + bcd.Output);
                if (bcd.ExitCode != 0)
                {
                    ShowError("Gagal mengaktifkan test signing.\n\n" + bcd.Output);
                    return;
                }
                testSigningChanged = true;
            }
            else if (testSigning == null)
            {
                DialogResult cont = MessageBox.Show(
                    "Status test signing tidak diketahui (bcdedit gagal). Lanjutkan setup?",
                    "Test signing", MessageBoxButtons.YesNo, MessageBoxIcon.Warning);
                if (cont != DialogResult.Yes) return;
            }

            if (!ImportCertificateCore(certificate)) return;
            RunInstall(source, !testSigningChanged, certificate);
        }

        private bool RunInstall(string source, bool startService, string certificatePath)
        {
            _busy = true;
            UseWaitCursor = true;
            try
            {
                string destination = Path.Combine(DataDir, @"driver\ext4drv.sys");
                Directory.CreateDirectory(Path.GetDirectoryName(destination));

                if (ServiceExists() && GetServiceState() != "Stopped")
                {
                    Log("Menghentikan service ext4drv...");
                    string prepareError;
                    if (!Ext4DriverControl.TryPrepareUnload(out prepareError))
                        Log("Prepare unload driver gagal: " + prepareError);
                    RunProcess("sc.exe", "stop ext4drv", 20000);
                    if (!WaitForServiceState("Stopped", 20))
                    {
                        ShowError("Service tidak berhenti. Unmount semua volume ext4 lalu coba lagi.");
                        return false;
                    }
                }

                string sourceFull = Path.GetFullPath(source);
                string destinationFull = Path.GetFullPath(destination);
                if (!string.Equals(sourceFull, destinationFull,
                                   StringComparison.OrdinalIgnoreCase))
                {
                    Log("Menyalin driver ke " + destination);
                    File.Copy(sourceFull, destinationFull, true);
                }
                else
                {
                    Log("Driver sudah berada di lokasi instalasi: " + destination);
                }

                string sourceCertificate = certificatePath;
                if (sourceCertificate == null) sourceCertificate = "";
                if (sourceCertificate.Length == 0) sourceCertificate = FindCertificatePath();
                if (sourceCertificate.Length > 0 && File.Exists(sourceCertificate))
                {
                    string certificateDestination = Path.Combine(
                        DataDir, @"driver\ext4drv.cer");
                    if (!string.Equals(Path.GetFullPath(sourceCertificate),
                                       Path.GetFullPath(certificateDestination),
                                       StringComparison.OrdinalIgnoreCase))
                    {
                        Log("Menyalin sertifikat uji ke " + certificateDestination);
                        File.Copy(sourceCertificate, certificateDestination, true);
                    }
                }

                if (ServiceExists())
                {
                    Log("Menghapus service lama...");
                    ProcessResult del = RunProcess("sc.exe", "delete ext4drv", 20000);
                    Log("sc delete: " + del.Output);
                    if (!WaitForServiceMissing(15))
                    {
                        ShowError("Service ext4drv masih ada setelah dihapus. " +
                                  "Restart Windows lalu coba lagi.");
                        return false;
                    }
                }

                Log("Membuat service ext4drv...");
                ProcessResult create = RunProcess("sc.exe",
                    "create ext4drv type= filesys start= demand binPath= " +
                    Quote(destination), 20000);
                Log("sc create: " + create.Output);
                if (create.ExitCode != 0)
                {
                    ShowError("Gagal membuat service ext4drv.\n\n" + create.Output);
                    return false;
                }

                if (!startService)
                {
                    Log("Service dibuat; start ditunda sampai reboot.");
                    MessageBox.Show("Service ext4drv terpasang. Reboot Windows, " +
                        "lalu klik Start di tab Status.",
                        "ext4win Control", MessageBoxButtons.OK, MessageBoxIcon.Information);
                    return true;
                }

                if (TestSigningActive() == false)
                {
                    Log("Service dibuat; test signing belum aktif, start ditunda.");
                    MessageBox.Show("Service ext4drv terpasang, tetapi test signing " +
                        "belum aktif.\n\nJalankan sebagai Administrator:\n" +
                        "  bcdedit /set testsigning on\n\n" +
                        "lalu reboot Windows. Setelah reboot, klik Start di tab Status.",
                        "ext4win Control", MessageBoxButtons.OK, MessageBoxIcon.Warning);
                    return true;
                }

                Log("Menjalankan service ext4drv...");
                ProcessResult start = RunProcess("sc.exe", "start ext4drv", 20000);
                Log("sc start: " + start.Output);
                if (start.ExitCode != 0)
                {
                    string hint = "";
                    if (start.Output.IndexOf("577", StringComparison.Ordinal) >= 0)
                    {
                        hint = "\n\nError 577 biasanya berarti test signing belum aktif " +
                               "atau baru diaktifkan tetapi Windows belum di-reboot.\n" +
                               "Jalankan sebagai Administrator:\n" +
                               "  bcdedit /set testsigning on\n" +
                               "lalu reboot Windows.";
                    }
                    ShowError("Gagal menjalankan driver.\n\n" + start.Output + hint +
                              "\n\nCek test signing, tanda tangan driver, dan Event Viewer.");
                    return false;
                }

                if (!WaitForServiceState("Running", 20))
                {
                    ShowError("Driver tidak mencapai status Running. Cek Event Viewer/Driver Verifier.");
                    return false;
                }

                MessageBox.Show("Service ext4drv terpasang dan berjalan.",
                    "ext4win Control", MessageBoxButtons.OK, MessageBoxIcon.Information);
                return true;
            }
            catch (Exception ex)
            {
                Log("Install gagal: " + ex);
                ShowError("Install gagal:\n" + ex.Message);
                return false;
            }
            finally
            {
                UseWaitCursor = false;
                _busy = false;
                RefreshServiceStatus();
            }
        }

        private void UninstallDriver(object sender, EventArgs e)
        {
            if (_busy) return;
            if (!ServiceExists())
            {
                MessageBox.Show("Service ext4drv belum terpasang.", "ext4win Control",
                    MessageBoxButtons.OK, MessageBoxIcon.Information);
                return;
            }

            string mounted = MountedExt4Letters();
            if (mounted.Length > 0)
            {
                ShowError("Masih ada volume ext4 ter-mount (" + mounted + "). " +
                          "Unmount dulu sebelum uninstall driver.");
                return;
            }

            DialogResult confirm = MessageBox.Show(
                "Uninstall service ext4drv?\n\n" +
                "Tindakan ini akan:\n" +
                "- mencabut policy tulis AllowWrite/WriteVolumeUuid,\n" +
                "- menghentikan dan menghapus service ext4drv,\n" +
                "- menghapus file driver di " + Path.Combine(DataDir, "driver") + ".\n\n" +
                "Sertifikat uji di certificate store TIDAK dihapus.\n\nLanjutkan?",
                "Uninstall driver", MessageBoxButtons.YesNo, MessageBoxIcon.Warning);
            if (confirm != DialogResult.Yes) return;

            _busy = true;
            UseWaitCursor = true;
            try
            {
                // Cabut policy lebih dulu supaya volume tidak bisa dibuka R/W
                // jika proses uninstall terhenti di tengah jalan.
                try
                {
                    SetPolicy(false, "");
                    Log("Policy tulis dicabut sebelum uninstall.");
                }
                catch (Exception ex)
                {
                    Log("Cabut policy saat uninstall gagal (lanjut): " + ex.Message);
                }

                if (GetServiceState() != "Stopped")
                {
                    string prepareError;
                    if (!Ext4DriverControl.TryPrepareUnload(out prepareError))
                        Log("Prepare unload driver gagal: " + prepareError);
                    ProcessResult stop = RunProcess("sc.exe", "stop ext4drv", 20000);
                    Log("sc stop: " + stop.Output);
                    if (!WaitForServiceState("Stopped", 20))
                    {
                        ShowError("Service tidak berhenti. Unmount semua volume ext4 " +
                                  "lalu coba lagi.\n\n" + stop.Output);
                        return;
                    }
                }

                ProcessResult delete = RunProcess("sc.exe", "delete ext4drv", 20000);
                Log("sc delete: " + delete.Output);
                if (!WaitForServiceMissing(20))
                {
                    ShowError("Service ext4drv masih ada setelah dihapus. " +
                              "Restart Windows lalu coba lagi.\n\n" + delete.Output);
                    return;
                }

                bool filesRemoved = RemoveInstalledDriverFiles();
                if (filesRemoved)
                {
                    SetStatus("Service ext4drv dan file driver dihapus.");
                    MessageBox.Show("Service ext4drv dan file driver terhapus.\n\n" +
                        "Sertifikat uji masih terpasang di certificate store; " +
                        "hapus manual jika tidak diperlukan.",
                        "ext4win Control", MessageBoxButtons.OK, MessageBoxIcon.Information);
                }
                else
                {
                    SetStatus("Service ext4drv dihapus, tetapi file driver masih ada.");
                }
            }
            catch (Exception ex)
            {
                Log("Uninstall gagal: " + ex);
                ShowError("Uninstall gagal:\n" + ex.Message);
            }
            finally
            {
                UseWaitCursor = false;
                _busy = false;
                RefreshServiceStatus();
                RefreshPolicy();
            }
        }

        private bool RemoveInstalledDriverFiles()
        {
            string directory = Path.Combine(DataDir, "driver");
            if (!Directory.Exists(directory)) return true;
            try
            {
                Directory.Delete(directory, true);
                Log("Folder driver dihapus: " + directory);
                return true;
            }
            catch (Exception ex)
            {
                Log("Hapus folder driver gagal: " + ex.Message);
                ShowError("Service sudah dihapus, tetapi file driver tidak bisa " +
                          "dihapus:\n" + directory + "\n\n" + ex.Message);
                return false;
            }
        }

        private void InstallCertificate(object sender, EventArgs e)
        {
            if (_busy) return;
            string certificate = FindCertificatePath();
            if (certificate.Length == 0 || !File.Exists(certificate))
            {
                using (OpenFileDialog dialog = new OpenFileDialog())
                {
                    dialog.Title = "Pilih sertifikat uji ext4drv.cer";
                    dialog.Filter = "Sertifikat (*.cer)|*.cer|Semua file (*.*)|*.*";
                    if (dialog.ShowDialog(this) != DialogResult.OK) return;
                    certificate = dialog.FileName;
                }
            }

            DialogResult confirm = MessageBox.Show(
                "Impor sertifikat uji berikut ke LocalMachine\\Root dan " +
                "LocalMachine\\TrustedPublisher?\n\n" + certificate +
                "\n\nHanya lakukan pada VM/komputer uji. Jangan impor sertifikat " +
                "yang tidak Anda buat sendiri.\n\nLanjutkan?",
                "Pasang sertifikat uji", MessageBoxButtons.YesNo, MessageBoxIcon.Warning);
            if (confirm != DialogResult.Yes) return;

            _busy = true;
            UseWaitCursor = true;
            try
            {
                if (!ImportCertificateCore(certificate)) return;
                MessageBox.Show("Sertifikat uji terpasang. Reboot jika test signing " +
                    "baru diaktifkan.", "ext4win Control", MessageBoxButtons.OK,
                    MessageBoxIcon.Information);
            }
            catch (Exception ex)
            {
                Log("Pasang sertifikat gagal: " + ex);
                ShowError("Pasang sertifikat gagal:\n" + ex.Message);
            }
            finally
            {
                UseWaitCursor = false;
                _busy = false;
            }
        }

        private bool ImportCertificateCore(string certificate)
        {
            string[] stores = new string[] { "Root", "TrustedPublisher" };
            foreach (string store in stores)
            {
                ProcessResult result = RunProcess("certutil.exe",
                    "-addstore -f " + store + " " + Quote(certificate), 30000);
                Log("certutil " + store + ": " + result.Output);
                if (result.ExitCode != 0)
                {
                    ShowError("Gagal memasang sertifikat ke " + store + ".\n\n" +
                              result.Output);
                    return false;
                }
            }
            return true;
        }

        private string FindCertificatePath()
        {
            string driver = _driverPath.Text.Trim();
            if (driver.Length > 0)
            {
                string candidate = Path.ChangeExtension(driver, ".cer");
                if (File.Exists(candidate)) return candidate;
                string directory = Path.GetDirectoryName(driver);
                if (!string.IsNullOrEmpty(directory))
                {
                    candidate = Path.Combine(directory, "ext4drv.cer");
                    if (File.Exists(candidate)) return candidate;
                    DirectoryInfo parent = Directory.GetParent(directory);
                    if (parent != null)
                    {
                        candidate = Path.Combine(parent.FullName, "ext4drv.cer");
                        if (File.Exists(candidate)) return candidate;
                    }
                }
            }

            string installed = Path.Combine(DataDir, @"driver\ext4drv.cer");
            return File.Exists(installed) ? installed : "";
        }

        private void StartDriver(object sender, EventArgs e)
        {
            if (_busy) return;
            if (!ServiceExists())
            {
                ShowError("Service ext4drv belum terpasang. Klik Install / Update dulu.");
                return;
            }
            if (GetServiceState() == "Running")
            {
                MessageBox.Show("Driver sudah berjalan.", "ext4win Control",
                    MessageBoxButtons.OK, MessageBoxIcon.Information);
                return;
            }
            _busy = true;
            UseWaitCursor = true;
            try
            {
                ProcessResult result = RunProcess("sc.exe", "start ext4drv", 20000);
                Log("sc start: " + result.Output);
                if (result.ExitCode != 0)
                {
                    ShowError("Gagal start driver.\n\n" + result.Output +
                              "\n\nPastikan test signing aktif dan driver ditandatangani.");
                    return;
                }
                if (!WaitForServiceState("Running", 20))
                {
                    ShowError("Driver tidak mencapai status Running.");
                    return;
                }
                SetStatus("Driver berjalan.");
            }
            finally
            {
                UseWaitCursor = false;
                _busy = false;
                RefreshServiceStatus();
            }
        }

        private void StopDriver(object sender, EventArgs e)
        {
            if (_busy) return;
            if (!ServiceExists()) return;
            if (GetServiceState() == "Stopped")
            {
                MessageBox.Show("Driver sudah berhenti.", "ext4win Control",
                    MessageBoxButtons.OK, MessageBoxIcon.Information);
                return;
            }

            string mounted = MountedExt4Letters();
            if (mounted.Length > 0)
            {
                ShowError("Masih ada volume ext4 ter-mount (" + mounted + "). " +
                          "Unmount dulu sebelum menghentikan driver.");
                return;
            }

            DialogResult confirm = MessageBox.Show(
                "Hentikan service ext4drv?\n\nSemua volume ext4 harus sudah di-unmount. " +
                "Jika masih ada handle terbuka, stop akan gagal.",
                "Stop driver", MessageBoxButtons.YesNo, MessageBoxIcon.Warning);
            if (confirm != DialogResult.Yes) return;
            _busy = true;
            UseWaitCursor = true;
            try
            {
                string prepareError;
                if (!Ext4DriverControl.TryPrepareUnload(out prepareError))
                    Log("Prepare unload driver gagal: " + prepareError);
                ProcessResult result = RunProcess("sc.exe", "stop ext4drv", 20000);
                Log("sc stop: " + result.Output);
                if (!WaitForServiceState("Stopped", 20))
                {
                    ShowError("Driver tidak berhenti. Unmount semua volume ext4 lalu coba lagi.\n\n" +
                              result.Output);
                    return;
                }
                SetStatus("Driver berhenti.");
            }
            finally
            {
                UseWaitCursor = false;
                _busy = false;
                RefreshServiceStatus();
            }
        }

        private bool ServiceExists()
        {
            try
            {
                using (ServiceController controller = new ServiceController(ServiceName))
                {
                    // Membaca Status memaksa ServiceController membuka service;
                    // InvalidOperationException/Win32Exception berarti tidak ada.
                    controller.Status.ToString();
                    return true;
                }
            }
            catch (InvalidOperationException)
            {
                return false;
            }
            catch (Win32Exception)
            {
                return false;
            }
        }

        private string GetServiceState()
        {
            try
            {
                using (ServiceController controller = new ServiceController(ServiceName))
                {
                    return controller.Status.ToString();
                }
            }
            catch (InvalidOperationException)
            {
                return "Tidak terpasang";
            }
            catch (Win32Exception)
            {
                return "Tidak terpasang";
            }
        }

        private bool WaitForServiceState(string desired, int seconds)
        {
            DateTime deadline = DateTime.UtcNow.AddSeconds(seconds);
            while (DateTime.UtcNow < deadline)
            {
                if (GetServiceState() == desired) return true;
                Application.DoEvents();
                System.Threading.Thread.Sleep(300);
            }
            return GetServiceState() == desired;
        }

        private bool WaitForServiceMissing(int seconds)
        {
            DateTime deadline = DateTime.UtcNow.AddSeconds(seconds);
            while (DateTime.UtcNow < deadline)
            {
                if (!ServiceExists()) return true;
                Application.DoEvents();
                System.Threading.Thread.Sleep(300);
            }
            return !ServiceExists();
        }

        private string GetServiceImagePath()
        {
            try
            {
                using (RegistryKey key = Registry.LocalMachine.OpenSubKey(ServiceKeyPath, false))
                {
                    if (key == null) return "";
                    object value = key.GetValue("ImagePath");
                    return value == null ? "" : Convert.ToString(value, CultureInfo.InvariantCulture);
                }
            }
            catch
            {
                return "";
            }
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct SystemCodeIntegrityInformation
        {
            public uint Length;
            public uint CodeIntegrityOptions;
        }

        [DllImport("ntdll.dll")]
        private static extern int NtQuerySystemInformation(
            int systemInformationClass,
            ref SystemCodeIntegrityInformation systemInformation,
            int systemInformationLength,
            out int returnLength);

        private const int SystemCodeIntegrityInformationClass = 103;
        private const uint CodeIntegrityOptionTestSign = 0x2;

        // Tanya kernel apakah test signing benar-benar aktif pada boot ini.
        // BCD bisa saja sudah "Yes" tetapi belum berlaku sampai reboot.
        private bool? TestSigningActive()
        {
            try
            {
                SystemCodeIntegrityInformation info =
                    new SystemCodeIntegrityInformation();
                info.Length = (uint)Marshal.SizeOf(
                    typeof(SystemCodeIntegrityInformation));
                int returnedLength;
                int status = NtQuerySystemInformation(
                    SystemCodeIntegrityInformationClass, ref info,
                    (int)info.Length, out returnedLength);
                if (status != 0) return null;
                return (info.CodeIntegrityOptions & CodeIntegrityOptionTestSign) != 0;
            }
            catch
            {
                return null;
            }
        }

        // Baris "testsigning" tidak muncul di bcdedit saat nilainya mati.
        private bool? TestSigningConfigured()
        {
            try
            {
                ProcessResult result = RunProcess("bcdedit.exe", "/enum {current}", 15000);
                if (result.ExitCode != 0) return null;

                // Output bcdedit bisa mengikuti bahasa Windows ("Yes"/"Ya").
                Match match = Regex.Match(result.Output,
                    @"(?im)^\s*testsigning\s+(\S+)");
                if (!match.Success) return false;

                string value = match.Groups[1].Value.Trim().ToLowerInvariant();
                if (value == "yes" || value == "ya" || value == "on" || value == "aktif")
                    return true;
                if (value == "no" || value == "tidak" || value == "off" ||
                    value == "nonaktif")
                    return false;
                return null;
            }
            catch
            {
                return null;
            }
        }

        private bool? TestSigningEnabled()
        {
            bool? active = TestSigningActive();
            if (active == true) return true;

            bool? configured = TestSigningConfigured();
            if (configured == false) return false;

            // BCD "Yes" tetapi kernel belum mengaktifkannya: menunggu reboot.
            if (active == false) return false;
            return configured;
        }

        // ------------------------------------------------------------- policy

        private sealed class PolicyInfo
        {
            public bool Allow;
            public string Uuid = "";
        }

        private PolicyInfo ReadPolicy()
        {
            PolicyInfo policy = new PolicyInfo();
            try
            {
                using (RegistryKey key = Registry.LocalMachine.OpenSubKey(ServiceKeyPath, false))
                {
                    if (key != null)
                    {
                        object allow = key.GetValue("AllowWrite");
                        if (allow != null)
                            policy.Allow = Convert.ToInt32(allow, CultureInfo.InvariantCulture) != 0;
                        object uuid = key.GetValue("WriteVolumeUuid");
                        if (uuid != null)
                            policy.Uuid = Convert.ToString(uuid, CultureInfo.InvariantCulture);
                    }
                }
                // Driver selalu membaca UUID dari Parameters (jika ada) dan
                // hanya memakai AllowWrite di sana bila nilai utama belum aktif.
                using (RegistryKey key = Registry.LocalMachine.OpenSubKey(
                    ServiceKeyPath + "\\Parameters", false))
                {
                    if (key != null)
                    {
                        object allow = key.GetValue("AllowWrite");
                        if (!policy.Allow && allow != null)
                            policy.Allow = Convert.ToInt32(allow, CultureInfo.InvariantCulture) != 0;
                        object uuid = key.GetValue("WriteVolumeUuid");
                        if (uuid != null)
                        {
                            string text = Convert.ToString(uuid, CultureInfo.InvariantCulture);
                            // Nilai kosong di Parameters tidak menimpa UUID utama;
                            // driver juga mengabaikannya.
                            if (!string.IsNullOrEmpty(text)) policy.Uuid = text;
                        }
                    }
                }
            }
            catch (Exception ex)
            {
                Log("Baca policy gagal: " + ex.Message);
            }
            return policy;
        }

        private void RefreshPolicy()
        {
            PolicyInfo policy = ReadPolicy();
            _loadingPolicy = true;
            try
            {
                _allowWrite.Checked = policy.Allow;
                _uuidBox.Text = policy.Uuid;
                _autoUuid = "";
            }
            finally
            {
                _loadingPolicy = false;
            }

            UpdatePolicyLabel(policy);
            if (_mountInfo != null) UpdateMountInfo();
        }

        private void UpdatePolicyLabel(PolicyInfo policy)
        {
            string uuidText = policy.Uuid.Length == 0 ? "(kosong)" : policy.Uuid;
            string normalized = NormalizeUuid(policy.Uuid);
            bool live = policy.Allow && normalized == LiveUuid;
            bool zero = policy.Allow && normalized == ZeroUuid;

            if (live || zero)
            {
                _policyLabel.Text = "AllowWrite=1, UUID=" + uuidText +
                    (live ? " (PARTISI LIVE!)" : " (UUID NOL!)");
                _policyLabel.ForeColor = Color.Red;
                _policyCurrent.Text = live
                    ? "PERINGATAN: policy tulis menunjuk UUID partisi Linux live. " +
                      "Klik Cabut izin tulis sekarang."
                    : "PERINGATAN: policy tulis memakai UUID nol yang bisa cocok dengan " +
                      "banyak volume. Klik Cabut izin tulis sekarang.";
                _policyCurrent.ForeColor = Color.Red;
                SetStatus("PERINGATAN: policy tulis tidak aman. Cabut izin tulis sekarang.");
                return;
            }

            _policyLabel.Text = policy.Allow
                ? "AllowWrite=1, UUID=" + uuidText
                : "read-only (AllowWrite tidak aktif)";
            _policyLabel.ForeColor = policy.Allow ? Color.DarkRed : Color.DarkGreen;
            _policyCurrent.Text = policy.Allow
                ? "Policy aktif: AllowWrite=1, WriteVolumeUuid=" + uuidText
                : "Policy saat ini: read-only (AllowWrite tidak aktif).";
            _policyCurrent.ForeColor = policy.Allow ? Color.DarkRed : Color.DarkGreen;
        }

        private void PolicyCheckChanged(object sender, EventArgs e)
        {
            if (_loadingPolicy) return;
            if (!_allowWrite.Checked) _writeAck.Checked = false;
        }

        private void UseSelectedUuid(object sender, EventArgs e)
        {
            if (_busy) return;
            VolumeInfo volume = SelectedVolume();
            if (volume == null)
            {
                ShowError("Pilih volume ext4 di tab Mount terlebih dahulu.");
                return;
            }
            if (!volume.IsExt4 || volume.Uuid.Length == 0)
            {
                ShowError("UUID belum terbaca. Kembali ke tab Mount, klik Scan ext4, " +
                          "lalu pilih volume ext4.");
                return;
            }

            string normalized = NormalizeUuid(volume.Uuid);
            if (normalized == null)
            {
                ShowError("UUID volume tidak valid.");
                return;
            }
            if (normalized == LiveUuid)
            {
                ShowError("UUID ini adalah partisi Linux live yang dilindungi. " +
                          "Tidak boleh dipakai untuk mode tulis.");
                return;
            }
            if (normalized == ZeroUuid)
            {
                ShowError("UUID volume nol tidak boleh dipakai untuk mode tulis. " +
                          "Buat UUID unik untuk VHD/partisi uji.");
                return;
            }

            _uuidBox.Text = FormatUuidHyphen(normalized);
            _autoUuid = "";
            SetStatus("UUID volume terpilih dimasukkan. Periksa kembali sebelum menerapkan.");
        }

        // Isi otomatis hanya bila field masih kosong atau masih berisi UUID
        // hasil pilihan sebelumnya. UUID policy/manual tidak ditimpa.
        private void AutoFillUuidFromSelection()
        {
            if (_loadingPolicy) return;
            VolumeInfo volume = SelectedVolume();
            if (volume == null || !volume.IsExt4 || volume.Uuid.Length == 0) return;

            string normalized = NormalizeUuid(volume.Uuid);
            if (normalized == null || normalized == LiveUuid || normalized == ZeroUuid)
                return;

            string raw = _uuidBox.Text.Trim();
            string current = NormalizeUuid(raw);
            if (raw.Length > 0 && current == null) return;
            if (current != null && current != _autoUuid) return;
            if (current == normalized) return;

            _uuidBox.Text = FormatUuidHyphen(normalized);
            _autoUuid = normalized;
            SetStatus("UUID volume terpilih dimasukkan otomatis. Periksa sebelum menerapkan.");
        }

        private void ApplyPolicy(object sender, EventArgs e)
        {
            if (_busy || _loadingPolicy) return;
            string normalized = NormalizeUuid(_uuidBox.Text);
            if (normalized == null)
            {
                ShowError("WriteVolumeUuid harus 32 digit hex (boleh dengan '-' atau {braces}).");
                return;
            }
            if (normalized == LiveUuid)
            {
                ShowError("UUID partisi Linux live dilindungi. Policy tulis ditolak.");
                return;
            }
            if (normalized == ZeroUuid)
            {
                ShowError("UUID nol tidak boleh dipakai untuk policy tulis. " +
                          "Buat UUID unik untuk VHD/partisi uji.");
                return;
            }

            if (!_allowWrite.Checked)
            {
                DialogResult revoke = MessageBox.Show(
                    "AllowWrite tidak dicentang. Cabut izin tulis sekarang?",
                    "Cabut policy tulis", MessageBoxButtons.YesNo, MessageBoxIcon.Question);
                if (revoke != DialogResult.Yes) return;
                try
                {
                    SetPolicy(false, "");
                    _writeAck.Checked = false;
                    Log("Policy tulis dicabut lewat tombol Terapkan.");
                    RefreshPolicy();
                }
                catch (Exception ex)
                {
                    Log("Cabut policy gagal: " + ex);
                    ShowError("Gagal menghapus registry policy:\n" + ex.Message);
                }
                return;
            }

            if (!_writeAck.Checked)
            {
                ShowError("Centang pernyataan backup/risiko sebelum mengaktifkan mode tulis.");
                return;
            }

            DialogResult confirm = MessageBox.Show(
                "Aktifkan mode tulis untuk UUID:\n" + FormatUuidHyphen(normalized) +
                "\n\nPastikan ini UUID VHD/partisi uji yang disposable, bukan partisi Linux live. " +
                "Setelah diterapkan, unmount dan mount ulang volume agar policy dibaca driver.",
                "Aktifkan mode tulis", MessageBoxButtons.YesNo, MessageBoxIcon.Warning);
            if (confirm != DialogResult.Yes) return;

            try
            {
                SetPolicy(true, normalized);
                _writeAck.Checked = false;
                Log("Policy tulis diterapkan untuk UUID " + normalized);
                RefreshPolicy();
                MessageBox.Show("Policy tulis diterapkan. Unmount/remount volume agar berlaku.",
                    "ext4win Control", MessageBoxButtons.OK, MessageBoxIcon.Information);
            }
            catch (Exception ex)
            {
                Log("Set policy gagal: " + ex);
                ShowError("Gagal menulis registry policy:\n" + ex.Message);
            }
        }

        private void RevokePolicy(object sender, EventArgs e)
        {
            if (_busy) return;
            DialogResult confirm = MessageBox.Show(
                "Cabut AllowWrite dan WriteVolumeUuid? Volume yang sedang ter-mount " +
                "tetap memakai mode saat mount sampai di-unmount.",
                "Cabut izin tulis", MessageBoxButtons.YesNo, MessageBoxIcon.Question);
            if (confirm != DialogResult.Yes) return;
            try
            {
                SetPolicy(false, "");
                _writeAck.Checked = false;
                Log("Policy tulis dicabut.");
                RefreshPolicy();
            }
            catch (Exception ex)
            {
                Log("Cabut policy gagal: " + ex);
                ShowError("Gagal menghapus registry policy:\n" + ex.Message);
            }
        }

        private void SetPolicy(bool enable, string normalizedUuid)
        {
            using (RegistryKey key = Registry.LocalMachine.OpenSubKey(ServiceKeyPath, true))
            {
                if (key == null)
                    throw new InvalidOperationException(
                        "Key service ext4drv tidak ditemukan. Install driver terlebih dahulu.");

                // Hapus nilai bayangan di Parameters lebih dulu. Driver selalu
                // memakai UUID dari sana bila ada, jadi jangan sampai mount
                // concurrent membaca policy lama.
                using (RegistryKey parameters = Registry.LocalMachine.OpenSubKey(
                    ServiceKeyPath + "\\Parameters", true))
                {
                    if (parameters != null)
                    {
                        parameters.DeleteValue("AllowWrite", false);
                        parameters.DeleteValue("WriteVolumeUuid", false);
                    }
                }

                if (enable)
                {
                    key.SetValue("AllowWrite", 1, RegistryValueKind.DWord);
                    key.SetValue("WriteVolumeUuid", normalizedUuid, RegistryValueKind.String);
                }
                else
                {
                    key.DeleteValue("AllowWrite", false);
                    key.DeleteValue("WriteVolumeUuid", false);
                }
            }
        }

        private static string NormalizeUuid(string text)
        {
            if (text == null) return null;
            // Driver hanya mengabaikan '-', '{', dan '}'. Spasi di tengah
            // ditolak agar tampilan aplikasi tidak berbeda dari hasil mount.
            string trimmed = text.Trim();
            StringBuilder builder = new StringBuilder(32);
            foreach (char c in trimmed)
            {
                if (c == '-' || c == '{' || c == '}') continue;
                bool hex = (c >= '0' && c <= '9') ||
                           (c >= 'a' && c <= 'f') ||
                           (c >= 'A' && c <= 'F');
                if (!hex) return null;
                builder.Append(char.ToLowerInvariant(c));
            }
            return builder.Length == 32 ? builder.ToString() : null;
        }

        private static string FormatUuidHyphen(string uuid)
        {
            if (uuid == null || uuid.Length != 32) return uuid ?? "";
            return uuid.Substring(0, 8) + "-" +
                   uuid.Substring(8, 4) + "-" +
                   uuid.Substring(12, 4) + "-" +
                   uuid.Substring(16, 4) + "-" +
                   uuid.Substring(20, 12);
        }

        private bool IsWriteAllowed(string uuid)
        {
            string normalized = NormalizeUuid(uuid);
            if (normalized == null) return false;
            PolicyInfo policy = ReadPolicy();
            string policyUuid = NormalizeUuid(policy.Uuid);
            return policy.Allow && policyUuid != null && policyUuid == normalized;
        }

        private bool PolicyTargetsUnsafeVolume()
        {
            PolicyInfo policy = ReadPolicy();
            if (!policy.Allow) return false;
            string normalized = NormalizeUuid(policy.Uuid);
            return normalized == LiveUuid || normalized == ZeroUuid;
        }

        // ------------------------------------------------------------ volumes

        private sealed class VolumeInfo
        {
            public string DeviceId = "";
            public string DriveLetter = "";
            public string Label = "";
            public string FileSystem = "";
            public ulong Capacity;
            public bool IsExt4;
            public string Uuid = "";
            public string Ext4Label = "";
            public uint BlockSize;
            public bool ProbeAttempted;
            public string ProbeError = "";

            public string DisplayLabel
            {
                get
                {
                    if (IsExt4 && Ext4Label.Length > 0) return Ext4Label;
                    if (Label.Length > 0) return Label;
                    return "(tanpa label)";
                }
            }

            public string DisplayFileSystem
            {
                get
                {
                    if (IsExt4) return "ext4";
                    if (FileSystem.Length > 0) return FileSystem;
                    return "RAW/tidak dikenal";
                }
            }
        }

        private void RefreshVolumesClick(object sender, EventArgs e)
        {
            RefreshVolumes(false);
        }

        private void ScanVolumesClick(object sender, EventArgs e)
        {
            RefreshVolumes(true);
        }

        private void RefreshVolumes(bool scan)
        {
            if (_busy) return;
            _busy = true;
            UseWaitCursor = true;
            try
            {
                string selectedId = "";
                VolumeInfo selected = SelectedVolume();
                if (selected != null) selectedId = selected.DeviceId;

                Dictionary<string, VolumeInfo> old = new Dictionary<string, VolumeInfo>(
                    StringComparer.OrdinalIgnoreCase);
                foreach (VolumeInfo volume in _volumes)
                {
                    if (volume.DeviceId.Length > 0) old[volume.DeviceId] = volume;
                }

                List<VolumeInfo> volumes = EnumerateVolumes();
                foreach (VolumeInfo volume in volumes)
                {
                    VolumeInfo previous;
                    if (volume.DeviceId.Length > 0 &&
                        old.TryGetValue(volume.DeviceId, out previous) &&
                        (volume.FileSystem.Length == 0 ||
                         volume.FileSystem.Equals("ext4", StringComparison.OrdinalIgnoreCase) ||
                         volume.FileSystem.Equals("RAW", StringComparison.OrdinalIgnoreCase)))
                    {
                        volume.IsExt4 = previous.IsExt4;
                        volume.Uuid = previous.Uuid;
                        volume.Ext4Label = previous.Ext4Label;
                        volume.BlockSize = previous.BlockSize;
                        volume.ProbeAttempted = previous.ProbeAttempted;
                        volume.ProbeError = previous.ProbeError;
                    }
                }

                if (scan)
                {
                    SetStatus("Memindai superblock ext4...");
                    int found = 0;
                    foreach (VolumeInfo volume in volumes)
                    {
                        if (volume.FileSystem.Length > 0 &&
                            !volume.FileSystem.Equals("ext4", StringComparison.OrdinalIgnoreCase) &&
                            !volume.FileSystem.Equals("RAW", StringComparison.OrdinalIgnoreCase))
                        {
                            continue;
                        }

                        ProbeVolume(volume);
                        if (volume.IsExt4) found++;
                        Application.DoEvents();
                    }
                    SetStatus("Scan selesai: " + found + " volume ext4 ditemukan.");
                }

                _volumes = volumes;
                UpdateVolumeList(selectedId);
                UpdateLetterCombo();
            }
            catch (Exception ex)
            {
                Log("Refresh volume gagal: " + ex);
                SetStatus("Refresh volume gagal.");
            }
            finally
            {
                UseWaitCursor = false;
                _busy = false;
            }
        }

        private static List<VolumeInfo> EnumerateVolumes()
        {
            List<VolumeInfo> volumes = new List<VolumeInfo>();
            try
            {
                using (ManagementObjectSearcher searcher = new ManagementObjectSearcher(
                    "SELECT DeviceID, DriveLetter, Label, FileSystem, Capacity, DriveType " +
                    "FROM Win32_Volume"))
                using (ManagementObjectCollection results = searcher.Get())
                {
                    foreach (ManagementBaseObject item in results)
                    {
                        using (item)
                        {
                            uint driveType = ToUInt(item["DriveType"]);
                            // Hanya lewati CD/DVD. USB removable tetap discan
                            // karena sering dipakai sebagai media uji.
                            if (driveType == 5) continue;

                            VolumeInfo volume = new VolumeInfo();
                            volume.DeviceId = Convert.ToString(item["DeviceID"],
                                CultureInfo.InvariantCulture) ?? "";
                            volume.DriveLetter = Convert.ToString(item["DriveLetter"],
                                CultureInfo.InvariantCulture) ?? "";
                            volume.Label = Convert.ToString(item["Label"],
                                CultureInfo.InvariantCulture) ?? "";
                            volume.FileSystem = Convert.ToString(item["FileSystem"],
                                CultureInfo.InvariantCulture) ?? "";
                            volume.Capacity = ToULong(item["Capacity"]);
                            volumes.Add(volume);
                        }
                    }
                }
            }
            catch
            {
                // WMI bisa gagal pada sistem yang dibatasi; daftar kosong lebih aman.
            }

            volumes.Sort(delegate(VolumeInfo a, VolumeInfo b)
            {
                int byLetter = string.Compare(a.DriveLetter, b.DriveLetter,
                    StringComparison.OrdinalIgnoreCase);
                if (byLetter != 0) return byLetter;
                return string.Compare(a.DeviceId, b.DeviceId, StringComparison.OrdinalIgnoreCase);
            });
            return volumes;
        }

        private static uint ToUInt(object value)
        {
            if (value == null) return 0;
            try { return Convert.ToUInt32(value, CultureInfo.InvariantCulture); }
            catch { return 0; }
        }

        private static ulong ToULong(object value)
        {
            if (value == null) return 0;
            try { return Convert.ToUInt64(value, CultureInfo.InvariantCulture); }
            catch { return 0; }
        }

        private void ProbeVolume(VolumeInfo volume)
        {
            volume.ProbeAttempted = true;
            Ext4ProbeResult result = Ext4Probe.Read(volume);
            if (!result.IsExt4 && volume.IsExt4)
            {
                // Jangan hapus hasil scan lama hanya karena volume sedang ter-mount.
                return;
            }
            volume.IsExt4 = result.IsExt4;
            volume.Uuid = result.Uuid ?? "";
            volume.Ext4Label = result.Label ?? "";
            volume.BlockSize = result.BlockSize;
            volume.ProbeError = result.Error ?? "";
            if (result.IsExt4) volume.FileSystem = "ext4";
        }

        private void UpdateVolumeList(string selectedDeviceId)
        {
            _updatingVolumes = true;
            _volumeList.BeginUpdate();
            try
            {
                _volumeList.Items.Clear();
                foreach (VolumeInfo volume in _volumes)
                {
                    string uuidText = volume.IsExt4 && volume.Uuid.Length > 0
                        ? FormatUuidHyphen(volume.Uuid)
                        : "";
                    bool live = volume.IsExt4 &&
                                NormalizeUuid(volume.Uuid) == LiveUuid;
                    if (live) uuidText += "  [LIVE]";

                    ListViewItem item = new ListViewItem(volume.DriveLetter);
                    item.SubItems.Add(volume.DisplayLabel);
                    item.SubItems.Add(volume.DisplayFileSystem);
                    item.SubItems.Add(FormatSize(volume.Capacity));
                    item.SubItems.Add(uuidText);
                    item.SubItems.Add(volume.DeviceId);
                    item.Tag = volume;
                    if (volume.IsExt4)
                        item.ForeColor = live ? Color.Red : Color.DarkGreen;
                    _volumeList.Items.Add(item);
                    if (selectedDeviceId.Length > 0 &&
                        string.Equals(volume.DeviceId, selectedDeviceId,
                                      StringComparison.OrdinalIgnoreCase))
                    {
                        item.Selected = true;
                    }
                }
            }
            finally
            {
                _volumeList.EndUpdate();
                _updatingVolumes = false;
            }
            UpdateMountInfo();
            AutoFillUuidFromSelection();
        }

        private void UpdateLetterCombo()
        {
            string previous = _letterCombo.SelectedItem as string;
            HashSet<string> used = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            foreach (DriveInfo drive in DriveInfo.GetDrives())
            {
                string name = drive.Name.TrimEnd('\\');
                if (name.Length == 2 && name[1] == ':') used.Add(name);
            }
            foreach (VolumeInfo volume in _volumes)
            {
                if (volume.DriveLetter.Length == 2) used.Add(volume.DriveLetter);
            }

            _letterCombo.BeginUpdate();
            _letterCombo.Items.Clear();
            for (char letter = 'D'; letter <= 'Z'; letter++)
            {
                string candidate = letter + ":";
                if (!used.Contains(candidate)) _letterCombo.Items.Add(candidate);
            }
            _letterCombo.EndUpdate();

            if (previous != null && _letterCombo.Items.Contains(previous))
                _letterCombo.SelectedItem = previous;
            else if (_letterCombo.Items.Count > 0)
                _letterCombo.SelectedIndex = 0;
        }

        private void VolumeSelected(object sender, EventArgs e)
        {
            if (_updatingVolumes) return;
            UpdateMountInfo();
            AutoFillUuidFromSelection();
        }

        private void UpdateMountInfo()
        {
            VolumeInfo volume = SelectedVolume();
            if (volume == null)
            {
                _mountInfo.Text = "Pilih volume. Klik Scan ext4 untuk membaca UUID dari superblock.";
                return;
            }

            StringBuilder text = new StringBuilder();
            text.Append(volume.IsExt4 ? "ext4" : "belum terdeteksi ext4");
            if (volume.DriveLetter.Length > 0) text.Append("  |  mounted di " + volume.DriveLetter);
            if (volume.IsExt4)
            {
                text.Append("  |  UUID " + FormatUuidHyphen(volume.Uuid));
                text.Append("  |  blok " + volume.BlockSize + " B");
                if (NormalizeUuid(volume.Uuid) == LiveUuid)
                    text.Append("  |  PARTISI LIVE - JANGAN DITULIS");
                string mode;
                if (PolicyTargetsUnsafeVolume())
                    mode = "DIBLOKIR (policy tidak aman)";
                else
                    mode = IsWriteAllowed(volume.Uuid) ? "READ/WRITE" : "READ-ONLY";
                text.Append("  |  mode " + mode);
            }
            if (volume.ProbeError.Length > 0) text.Append("  |  " + volume.ProbeError);
            text.Append(Environment.NewLine + "Device: " + volume.DeviceId);
            _mountInfo.Text = text.ToString();
        }

        private VolumeInfo SelectedVolume()
        {
            if (_volumeList.SelectedItems.Count == 0) return null;
            return _volumeList.SelectedItems[0].Tag as VolumeInfo;
        }

        private void MountVolume(object sender, EventArgs e)
        {
            if (_busy) return;
            VolumeInfo volume = SelectedVolume();
            if (volume == null)
            {
                ShowError("Pilih volume terlebih dahulu.");
                return;
            }
            if (volume.DriveLetter.Length > 0 && IsDriveMounted(volume.DriveLetter))
            {
                if (IsExt4AtLetter(volume.DriveLetter))
                {
                    MessageBox.Show("Volume sudah ter-mount di " + volume.DriveLetter,
                        "ext4win Control", MessageBoxButtons.OK, MessageBoxIcon.Information);
                }
                else
                {
                    ShowError("Drive " + volume.DriveLetter + " sudah dipakai volume ini " +
                              "tetapi belum dikenali sebagai ext4. Klik Unmount dulu, " +
                              "lalu Mount lagi.");
                }
                return;
            }
            if (GetServiceState() != "Running")
            {
                ShowError("Service ext4drv belum berjalan. Start driver terlebih dahulu.");
                return;
            }
            if (PolicyTargetsUnsafeVolume())
            {
                ShowError("Policy tulis menunjuk UUID live atau UUID nol. " +
                          "Cabut izin tulis di tab Tulis sebelum mount.");
                return;
            }

            string letter = _letterCombo.SelectedItem as string;
            if (letter == null || letter.Length != 2)
            {
                ShowError("Tidak ada drive letter kosong. Lepas salah satu drive lalu refresh.");
                return;
            }
            if (IsDriveMounted(letter))
            {
                ShowError("Drive " + letter + " sudah dipakai.");
                return;
            }
            if (volume.DeviceId.Length == 0)
            {
                ShowError("Volume tidak punya device path.");
                return;
            }

            string normalized = NormalizeUuid(volume.Uuid);
            if (normalized == LiveUuid && IsWriteAllowed(LiveUuid))
            {
                ShowError("Policy tulis menunjuk partisi Linux live. Cabut policy di tab Tulis " +
                          "sebelum mount.");
                return;
            }

            if (!volume.IsExt4)
            {
                DialogResult cont = MessageBox.Show(
                    "Volume ini belum terdeteksi ext4. Tetap coba mount? " +
                    "Driver akan menolak jika superblock tidak valid.",
                    "Volume belum terverifikasi", MessageBoxButtons.YesNo,
                    MessageBoxIcon.Warning);
                if (cont != DialogResult.Yes) return;
            }

            string device = volume.DeviceId;
            if (!device.EndsWith("\\", StringComparison.Ordinal)) device += "\\";

            Log("Mount " + device + " -> " + letter);
            ProcessResult result = RunProcess("mountvol.exe",
                letter + " " + Quote(device), 30000);
            Log("mountvol: " + result.Output);
            if (result.ExitCode != 0)
            {
                ShowError("mountvol gagal.\n\n" + result.Output);
                return;
            }

            SetStatus("Menunggu filesystem ext4 muncul di " + letter + "...");
            string lastOutput;
            bool mounted;
            try
            {
                mounted = WaitForExt4(letter, 30, out lastOutput);
            }
            catch (Exception ex)
            {
                mounted = false;
                lastOutput = ex.Message;
            }
            if (!mounted)
            {
                try { RunProcess("mountvol.exe", letter + " /p", 15000); }
                catch { }
                ShowError("Volume tidak dikenali sebagai ext4 di " + letter + ".\n\n" +
                          lastOutput);
                return;
            }

            string mode = volume.IsExt4
                ? (IsWriteAllowed(volume.Uuid) ? "READ/WRITE" : "READ-ONLY")
                : "mengikuti policy driver";
            Log("Mount berhasil: " + letter + " (" + mode + ")");
            SetStatus("Volume ter-mount di " + letter + " (" + mode + ").");
            RefreshVolumes(false);
            MessageBox.Show("Volume ter-mount di " + letter + " (" + mode + ").",
                "ext4win Control", MessageBoxButtons.OK, MessageBoxIcon.Information);
        }

        private static string MountedExt4Letters()
        {
            StringBuilder letters = new StringBuilder();
            try
            {
                foreach (DriveInfo drive in DriveInfo.GetDrives())
                {
                    if (drive.DriveType != DriveType.Fixed &&
                        drive.DriveType != DriveType.Removable)
                    {
                        continue;
                    }
                    string name = drive.Name.TrimEnd('\\');
                    if (name.Length != 2 || !IsExt4AtLetter(name)) continue;
                    if (letters.Length > 0) letters.Append(", ");
                    letters.Append(name);
                }
            }
            catch
            {
                // Bila enumerasi gagal, jangan blokir aksi karena false positive.
            }
            return letters.ToString();
        }

        private static bool IsExt4AtLetter(string letter)
        {
            try
            {
                ProcessResult result = RunProcess("fsutil.exe",
                    "fsinfo volumeinfo " + letter, 10000);
                return result.ExitCode == 0 &&
                       result.Output.IndexOf("ext4", StringComparison.OrdinalIgnoreCase) >= 0;
            }
            catch
            {
                return false;
            }
        }

        private bool WaitForExt4(string letter, int seconds, out string lastOutput)
        {
            DateTime deadline = DateTime.UtcNow.AddSeconds(seconds);
            lastOutput = "";
            while (DateTime.UtcNow < deadline)
            {
                ProcessResult result = RunProcess("fsutil.exe",
                    "fsinfo volumeinfo " + letter, 10000);
                lastOutput = result.Output;
                if (result.ExitCode == 0 &&
                    lastOutput.IndexOf("ext4", StringComparison.OrdinalIgnoreCase) >= 0)
                {
                    return true;
                }
                System.Threading.Thread.Sleep(500);
            }
            return false;
        }

        private void UnmountVolume(object sender, EventArgs e)
        {
            if (_busy) return;
            string letter = "";
            VolumeInfo volume = SelectedVolume();
            if (volume != null && volume.DriveLetter.Length == 2)
                letter = volume.DriveLetter;
            else if (_letterCombo.SelectedItem != null)
                letter = _letterCombo.SelectedItem as string;

            if (letter == null || letter.Length != 2)
            {
                ShowError("Pilih volume yang ter-mount atau drive letter target.");
                return;
            }
            if (!IsDriveMounted(letter))
            {
                ShowError("Drive " + letter + " tidak sedang ter-mount.");
                return;
            }

            DialogResult confirm = MessageBox.Show(
                "Unmount " + letter + "?\n\nTutup semua file/folder yang memakai drive ini.",
                "Unmount", MessageBoxButtons.YesNo, MessageBoxIcon.Warning);
            if (confirm != DialogResult.Yes) return;

            Log("Unmount " + letter);
            ProcessResult result = RunProcess("mountvol.exe", letter + " /p", 20000);
            Log("mountvol /p: " + result.Output);
            if (result.ExitCode != 0)
            {
                ShowError("Unmount gagal.\n\n" + result.Output);
                return;
            }

            DateTime deadline = DateTime.UtcNow.AddSeconds(10);
            while (DateTime.UtcNow < deadline && IsDriveMounted(letter))
            {
                System.Threading.Thread.Sleep(300);
            }
            if (IsDriveMounted(letter))
            {
                ShowError("Unmount belum selesai: drive " + letter + " masih terpasang. " +
                          "Tutup semua file/Explorer yang memakainya lalu coba lagi.");
                RefreshVolumes(false);
                return;
            }
            SetStatus("Volume " + letter + " dilepas.");
            RefreshVolumes(false);
        }

        private void OpenVolume(object sender, EventArgs e)
        {
            VolumeInfo volume = SelectedVolume();
            string letter = volume != null && volume.DriveLetter.Length == 2
                ? volume.DriveLetter
                : _letterCombo.SelectedItem as string;
            if (letter == null || letter.Length != 2 || !IsDriveMounted(letter))
            {
                ShowError("Volume belum ter-mount. Mount terlebih dahulu.");
                return;
            }
            Process.Start("explorer.exe", letter + "\\");
        }

        // -------------------------------------------------------------- probe

        private sealed class Ext4ProbeResult
        {
            public bool IsExt4;
            public string Uuid = "";
            public string Label = "";
            public uint BlockSize;
            public string Error = "";
        }

        private static class Ext4Probe
        {
            private const uint GenericRead = 0x80000000;
            private const uint FileShareRead = 0x00000001;
            private const uint FileShareWrite = 0x00000002;
            private const uint FileShareDelete = 0x00000004;
            private const uint OpenExisting = 3;

            [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
            private static extern SafeFileHandle CreateFile(
                string fileName,
                uint desiredAccess,
                uint shareMode,
                IntPtr securityAttributes,
                uint creationDisposition,
                uint flagsAndAttributes,
                IntPtr templateFile);

            [DllImport("kernel32.dll", SetLastError = true)]
            private static extern bool ReadFile(
                SafeFileHandle file,
                [Out] byte[] buffer,
                uint numberOfBytesToRead,
                out uint numberOfBytesRead,
                IntPtr overlapped);

            public static Ext4ProbeResult Read(VolumeInfo volume)
            {
                string lastError = "";
                foreach (string path in BuildPaths(volume))
                {
                    try
                    {
                        using (SafeFileHandle handle = CreateFile(path, GenericRead,
                            FileShareRead | FileShareWrite | FileShareDelete,
                            IntPtr.Zero, OpenExisting, 0, IntPtr.Zero))
                        {
                            if (handle.IsInvalid)
                            {
                                lastError = new Win32Exception(
                                    Marshal.GetLastWin32Error()).Message;
                                continue;
                            }

                            byte[] buffer = new byte[8192];
                            uint read;
                            if (!ReadFile(handle, buffer, (uint)buffer.Length, out read,
                                          IntPtr.Zero))
                            {
                                lastError = new Win32Exception(
                                    Marshal.GetLastWin32Error()).Message;
                                continue;
                            }
                            if (read < 2048)
                            {
                                lastError = "volume terlalu kecil";
                                continue;
                            }
                            return Parse(buffer);
                        }
                    }
                    catch (Exception ex)
                    {
                        lastError = ex.Message;
                    }
                }

                Ext4ProbeResult failed = new Ext4ProbeResult();
                failed.Error = lastError.Length == 0 ? "tidak bisa membuka volume" : lastError;
                return failed;
            }

            private static List<string> BuildPaths(VolumeInfo volume)
            {
                List<string> paths = new List<string>();
                if (volume.DriveLetter.Length == 2)
                    paths.Add(@"\\.\" + volume.DriveLetter);

                string device = (volume.DeviceId ?? "").Trim();
                if (device.Length > 0)
                {
                    if (!device.EndsWith("\\", StringComparison.Ordinal)) device += "\\";
                    paths.Add(device);
                    if (device.StartsWith(@"\\?\", StringComparison.Ordinal))
                        paths.Add(@"\\.\" + device.Substring(4));
                    if (device.StartsWith(@"\??\", StringComparison.Ordinal))
                        paths.Add(@"\\.\" + device.Substring(4));
                }
                return paths;
            }

            private static Ext4ProbeResult Parse(byte[] buffer)
            {
                Ext4ProbeResult result = new Ext4ProbeResult();
                const int superblock = 1024;
                if (buffer.Length < superblock + 1024) return result;
                if (buffer[superblock + 0x38] != 0x53 ||
                    buffer[superblock + 0x39] != 0xEF)
                {
                    return result;
                }

                result.IsExt4 = true;
                result.Uuid = ReadUuid(buffer, superblock + 0x68);
                result.Label = ReadLabel(buffer, superblock + 0x78, 16);
                uint logBlockSize = BitConverter.ToUInt32(buffer, superblock + 0x18);
                if (logBlockSize <= 6)
                    result.BlockSize = (uint)(1024u << (int)logBlockSize);
                else
                    result.BlockSize = 0;
                return result;
            }

            private static string ReadUuid(byte[] buffer, int offset)
            {
                StringBuilder builder = new StringBuilder(32);
                for (int i = 0; i < 16; i++)
                    builder.Append(buffer[offset + i].ToString("x2", CultureInfo.InvariantCulture));
                return builder.ToString();
            }

            private static string ReadLabel(byte[] buffer, int offset, int maxLength)
            {
                int length = 0;
                while (length < maxLength && buffer[offset + length] != 0) length++;
                if (length == 0) return "";
                return Encoding.UTF8.GetString(buffer, offset, length).Trim();
            }
        }

        // ------------------------------------------------------------ helpers

        private sealed class ProcessResult
        {
            public readonly int ExitCode;
            public readonly string Output;

            public ProcessResult(int exitCode, string output)
            {
                ExitCode = exitCode;
                Output = output ?? "";
            }
        }

        private static ProcessResult RunProcess(string fileName, string arguments, int timeoutMs)
        {
            ProcessStartInfo info = new ProcessStartInfo(fileName, arguments);
            info.UseShellExecute = false;
            info.CreateNoWindow = true;
            info.RedirectStandardOutput = true;
            info.RedirectStandardError = true;

            StringBuilder stdout = new StringBuilder();
            StringBuilder stderr = new StringBuilder();

            using (Process process = new Process())
            {
                process.StartInfo = info;
                process.OutputDataReceived += delegate(object sender, DataReceivedEventArgs e)
                {
                    if (e.Data != null) lock (stdout) stdout.AppendLine(e.Data);
                };
                process.ErrorDataReceived += delegate(object sender, DataReceivedEventArgs e)
                {
                    if (e.Data != null) lock (stderr) stderr.AppendLine(e.Data);
                };
                process.Start();
                process.BeginOutputReadLine();
                process.BeginErrorReadLine();

                bool exited = process.WaitForExit(timeoutMs);
                if (!exited)
                {
                    try { process.Kill(); }
                    catch { }
                    process.WaitForExit(5000);
                }
                else
                {
                    // Flush output async.
                    process.WaitForExit();
                }

                string output;
                lock (stdout) output = stdout.ToString();
                lock (stderr) output += stderr.ToString();
                return new ProcessResult(exited ? process.ExitCode : -1, output.Trim());
            }
        }

        private static string Quote(string value)
        {
            string text = value ?? "";
            // CommandLineToArgvW memperlakukan backslash sebelum kutip penutup
            // sebagai escape. Gandakan bila path berakhir dengan '\' agar
            // mountvol menerima path volume lengkap.
            if (text.EndsWith("\\", StringComparison.Ordinal)) text += "\\";
            return "\"" + text.Replace("\"", "\\\"") + "\"";
        }

        private static bool IsDriveMounted(string letter)
        {
            if (letter == null || letter.Length != 2) return false;
            try
            {
                foreach (DriveInfo drive in DriveInfo.GetDrives())
                {
                    if (string.Equals(drive.Name, letter + "\\",
                                      StringComparison.OrdinalIgnoreCase))
                    {
                        return true;
                    }
                }
                return false;
            }
            catch
            {
                // Fallback bila enumerasi drive gagal.
                return Directory.Exists(letter + "\\");
            }
        }

        private static string FormatSize(ulong bytes)
        {
            if (bytes == 0) return "?";
            double gigabytes = bytes / 1073741824.0;
            if (gigabytes >= 1.0)
                return gigabytes.ToString("0.0", CultureInfo.InvariantCulture) + " GB";
            double megabytes = bytes / 1048576.0;
            if (megabytes >= 1.0)
                return megabytes.ToString("0", CultureInfo.InvariantCulture) + " MB";
            return (bytes / 1024.0).ToString("0", CultureInfo.InvariantCulture) + " KB";
        }

        private static string FindDefaultDriverPath()
        {
            string directory = AppDomain.CurrentDomain.BaseDirectory;
            for (int i = 0; i < 6; i++)
            {
                string[] candidates = new string[]
                {
                    Path.Combine(directory, @"driver\x64\Release\ext4drv\ext4drv.sys"),
                    Path.Combine(directory, @"driver\x64\Release\ext4drv.sys"),
                    Path.Combine(directory, @"driver\ext4drv.sys")
                };
                foreach (string candidate in candidates)
                {
                    if (File.Exists(candidate)) return candidate;
                }
                DirectoryInfo parent = Directory.GetParent(directory);
                if (parent == null) break;
                directory = parent.FullName;
            }

            string installed = Path.Combine(DataDir, @"driver\ext4drv.sys");
            if (File.Exists(installed)) return installed;
            return ExtractEmbeddedDriver();
        }

        // Build rilis membundel ext4drv.sys/.inf/.cer ke dalam EXE. Ekstrak ke
        // %ProgramData%\ext4win\driver supaya Setup Otomatis dan service bisa
        // memakai path yang stabil tanpa folder driver eksternal.
        private static string ExtractEmbeddedDriver()
        {
            try
            {
                System.Reflection.Assembly assembly =
                    System.Reflection.Assembly.GetExecutingAssembly();
                using (Stream system = assembly.GetManifestResourceStream("ext4drv.sys"))
                {
                    if (system == null) return "";
                    string directory = Path.Combine(DataDir, "driver");
                    Directory.CreateDirectory(directory);
                    string destination = Path.Combine(directory, "ext4drv.sys");
                    using (FileStream file = File.Create(destination))
                    {
                        system.CopyTo(file);
                    }
                    ExtractEmbeddedFile(assembly, "ext4drv.inf",
                        Path.Combine(directory, "ext4drv.inf"));
                    ExtractEmbeddedFile(assembly, "ext4drv.cer",
                        Path.Combine(directory, "ext4drv.cer"));
                    return destination;
                }
            }
            catch
            {
                return "";
            }
        }

        private static void ExtractEmbeddedFile(System.Reflection.Assembly assembly,
            string name, string destination)
        {
            using (Stream source = assembly.GetManifestResourceStream(name))
            {
                if (source == null) return;
                using (FileStream file = File.Create(destination))
                {
                    source.CopyTo(file);
                }
            }
        }

        private void BrowseDriver(object sender, EventArgs e)
        {
            using (OpenFileDialog dialog = new OpenFileDialog())
            {
                dialog.Title = "Pilih ext4drv.sys";
                dialog.Filter = "Driver (*.sys)|*.sys|Semua file (*.*)|*.*";
                if (dialog.ShowDialog(this) == DialogResult.OK)
                    _driverPath.Text = dialog.FileName;
            }
        }

        private void ClearLog(object sender, EventArgs e)
        {
            _log.Clear();
        }

        private void Log(string message)
        {
            string line = DateTime.Now.ToString("HH:mm:ss", CultureInfo.InvariantCulture) +
                          "  " + message;
            if (_log != null)
            {
                _log.AppendText(line + Environment.NewLine);
            }
            try
            {
                Directory.CreateDirectory(DataDir);
                File.AppendAllText(Path.Combine(DataDir, "control.log"),
                    line + Environment.NewLine);
            }
            catch
            {
                // Log file opsional; jangan gagalkan aksi utama.
            }
        }

        private void SetStatus(string message)
        {
            if (_statusLabel != null) _statusLabel.Text = message;
        }

        private void ShowError(string message)
        {
            Log("ERROR: " + message);
            MessageBox.Show(message, "ext4win Control", MessageBoxButtons.OK,
                MessageBoxIcon.Error);
        }
    }
}
