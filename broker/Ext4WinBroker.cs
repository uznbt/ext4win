// ext4win broker: privileged raw-disk I/O proxy untuk ext4ref.
//
// Service berjalan sebagai LocalSystem. Client (user biasa) mengirim request
// baca/tulis lewat named pipe. Hanya device/offset/size yang tercantum di
// broker.ini yang diizinkan.
//
// Protokol biner little-endian:
//   handshake : "E4BR" u16 version u16 op=1 u32 pathLen u64 offset u64 size u8 writable path
//   read      : "E4BR" u16 version u16 op=2 u32 length u64 offset
//   write     : "E4BR" u16 version u16 op=3 u32 length u64 offset data
//   flush     : "E4BR" u16 version u16 op=4
//
// Response handshake : u32 status u32 sectorSize u32 maxChunk u32 msgLen msg
// Response read ok   : u32 status=0 u32 dataLen data
// Response read err  : u32 status=2 u32 msgLen msg
// Response write/flush: u32 status u32 msgLen msg

using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Globalization;
using System.IO;
using System.IO.Pipes;
using System.Runtime.InteropServices;
using System.Security.AccessControl;
using System.Security.Principal;
using System.ServiceProcess;
using System.Text;
using System.Threading;

namespace Ext4WinBroker
{
    internal static class Program
    {
        private static void Main(string[] args)
        {
            if (args.Length > 0 && args[0] == "--console")
            {
                BrokerService service = new BrokerService();
                service.StartConsole();
                Console.WriteLine("ext4win broker berjalan (console). Tekan Enter untuk berhenti.");
                Console.ReadLine();
                service.StopConsole();
                return;
            }
            ServiceBase.Run(new BrokerService());
        }
    }

    public sealed class BrokerService : ServiceBase
    {
        private BrokerServer _server;
        private Thread _thread;

        public BrokerService()
        {
            ServiceName = "ext4win-broker";
            CanStop = true;
            CanShutdown = true;
            AutoLog = true;
        }

        protected override void OnStart(string[] args)
        {
            try
            {
                _server = new BrokerServer();
            }
            catch (Exception ex)
            {
                BrokerLog.Write("start gagal: " + ex);
                throw;
            }
            _thread = new Thread(_server.Run);
            _thread.IsBackground = true;
            _thread.Name = "ext4win-broker-server";
            _thread.Start();
        }

        protected override void OnStop()
        {
            if (_server != null)
            {
                _server.Stop();
            }
            if (_thread != null)
            {
                _thread.Join(5000);
            }
            _server = null;
            _thread = null;
        }

        protected override void OnShutdown()
        {
            OnStop();
            base.OnShutdown();
        }

        public void StartConsole()
        {
            OnStart(new string[0]);
        }

        public void StopConsole()
        {
            OnStop();
        }
    }

    internal sealed class AllowEntry
    {
        public string Device = "";
        public ulong Offset;
        public ulong Size;
        public int DiskNumber = -1;
        public int PartitionNumber = -1;
        public bool Auto;
    }

    internal sealed class BrokerConfig
    {
        public string PipeName = "ext4win-broker";
        public string UserSid = "";
        public List<AllowEntry> Allowed = new List<AllowEntry>();

        public static string DataDir
        {
            get
            {
                string overrideDir = Environment.GetEnvironmentVariable(
                    "EXT4WIN_BROKER_DATA");
                if (!string.IsNullOrEmpty(overrideDir))
                {
                    return overrideDir;
                }
                return Path.Combine(
                    Environment.GetFolderPath(Environment.SpecialFolder.CommonApplicationData),
                    "ext4win"
                );
            }
        }

        public static string ConfigPath
        {
            get
            {
                string overridePath = Environment.GetEnvironmentVariable(
                    "EXT4WIN_BROKER_CONFIG");
                if (!string.IsNullOrEmpty(overridePath))
                {
                    return overridePath;
                }
                return Path.Combine(DataDir, "broker.ini");
            }
        }

        public static BrokerConfig Load()
        {
            BrokerConfig config = new BrokerConfig();
            if (!File.Exists(ConfigPath))
            {
                throw new FileNotFoundException("config broker tidak ditemukan", ConfigPath);
            }
            foreach (string rawLine in File.ReadAllLines(ConfigPath))
            {
                string line = rawLine.Trim();
                if (line.Length == 0 || line.StartsWith("#") || line.StartsWith(";"))
                {
                    continue;
                }
                int eq = line.IndexOf('=');
                if (eq <= 0)
                {
                    continue;
                }
                string key = line.Substring(0, eq).Trim().ToLowerInvariant();
                string value = line.Substring(eq + 1).Trim();
                if (key == "pipe")
                {
                    config.PipeName = value;
                }
                else if (key == "user_sid")
                {
                    config.UserSid = value;
                }
                else if (key == "allow")
                {
                    AllowEntry entry = ParseAllow(value);
                    if (entry != null)
                    {
                        config.Allowed.Add(entry);
                    }
                }
            }
            if (config.PipeName.Length == 0)
            {
                throw new InvalidDataException("pipe name kosong");
            }
            return config;
        }

        private static AllowEntry ParseAllow(string value)
        {
            string[] parts = value.Split('|');
            if (parts.Length < 3)
            {
                return null;
            }
            AllowEntry entry = new AllowEntry();
            entry.Device = parts[0].Trim();
            if (entry.Device.Length == 0)
            {
                return null;
            }
            if (!ulong.TryParse(parts[1].Trim(), NumberStyles.Integer, CultureInfo.InvariantCulture, out entry.Offset))
            {
                return null;
            }
            if (!ulong.TryParse(parts[2].Trim(), NumberStyles.Integer, CultureInfo.InvariantCulture, out entry.Size))
            {
                return null;
            }
            if (parts.Length > 3)
            {
                int number;
                if (int.TryParse(parts[3].Trim(), NumberStyles.Integer, CultureInfo.InvariantCulture, out number))
                {
                    entry.DiskNumber = number;
                }
            }
            if (parts.Length > 4)
            {
                int number;
                if (int.TryParse(parts[4].Trim(), NumberStyles.Integer, CultureInfo.InvariantCulture, out number))
                {
                    entry.PartitionNumber = number;
                }
            }
            if (parts.Length > 5)
            {
                string auto = parts[5].Trim();
                entry.Auto = auto == "1" || auto.Equals("true", StringComparison.OrdinalIgnoreCase);
            }
            return entry;
        }
    }

    internal static class BrokerLog
    {
        private static readonly object Sync = new object();

        public static void Write(string message)
        {
            try
            {
                string dir = BrokerConfig.DataDir;
                Directory.CreateDirectory(dir);
                string path = Path.Combine(dir, "broker.log");
                string line = DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss", CultureInfo.InvariantCulture)
                    + " " + message + Environment.NewLine;
                lock (Sync)
                {
                    File.AppendAllText(path, line, Encoding.UTF8);
                }
            }
            catch
            {
                // Logging tidak boleh menjatuhkan service.
            }
        }
    }

    internal sealed class BrokerServer
    {
        private static readonly byte[] Magic = new byte[] { 0x45, 0x34, 0x42, 0x52 }; // E4BR
        private const ushort Version = 1;
        private const ushort OpHello = 1;
        private const ushort OpRead = 2;
        private const ushort OpWrite = 3;
        private const ushort OpFlush = 4;
        private const uint MaxChunk = 1024 * 1024;

        private volatile bool _stop;
        private readonly object _lock = new object();
        private readonly ReaderWriterLockSlim _ioLock =
            new ReaderWriterLockSlim(LockRecursionPolicy.NoRecursion);
        private static int _activeClients;
        private NamedPipeServerStream _currentPipe;
        private BrokerConfig _config;

        public BrokerServer()
        {
            _config = BrokerConfig.Load();
            BrokerLog.Write("broker dimuat; pipe=" + _config.PipeName
                + "; allow=" + _config.Allowed.Count.ToString(CultureInfo.InvariantCulture));
        }

        public void Run()
        {
            while (!_stop)
            {
                NamedPipeServerStream pipe = null;
                try
                {
                    pipe = CreatePipe();
                    lock (_lock)
                    {
                        _currentPipe = pipe;
                    }
                    pipe.WaitForConnection();
                    lock (_lock)
                    {
                        _currentPipe = null;
                    }
                    NamedPipeServerStream clientPipe = pipe;
                    pipe = null;
                    Thread thread = new Thread(
                        () => HandleClientSafe(clientPipe));
                    thread.IsBackground = true;
                    thread.Name = "ext4win-broker-client";
                    thread.Start();
                }
                catch (Exception ex)
                {
                    if (!_stop)
                    {
                        BrokerLog.Write("accept error: " + ex.Message);
                        // Jangan spin saat pipe sedang penuh/ACL gagal.
                        Thread.Sleep(100);
                    }
                }
                finally
                {
                    if (pipe != null)
                    {
                        lock (_lock)
                        {
                            if (_currentPipe == pipe)
                            {
                                _currentPipe = null;
                            }
                        }
                        try { pipe.Dispose(); } catch { }
                    }
                }
            }
        }

        private void HandleClientSafe(NamedPipeServerStream pipe)
        {
            int active = Interlocked.Increment(ref _activeClients);
            BrokerLog.Write("client mulai (aktif=" + active + ")");
            try
            {
                HandleClient(pipe);
            }
            catch (Exception ex)
            {
                if (!_stop)
                {
                    BrokerLog.Write("client error: " + ex.Message);
                }
            }
            finally
            {
                try { pipe.Dispose(); } catch { }
                active = Interlocked.Decrement(ref _activeClients);
                BrokerLog.Write("client selesai (aktif=" + active + ")");
            }
        }

        public void Stop()
        {
            _stop = true;
            lock (_lock)
            {
                if (_currentPipe != null)
                {
                    try { _currentPipe.Dispose(); } catch { }
                    _currentPipe = null;
                }
            }
        }

        private NamedPipeServerStream CreatePipe()
        {
            PipeSecurity security = new PipeSecurity();
            security.SetAccessRuleProtection(true, false);
            // Deny harus lebih dulu agar tidak kalah oleh allow berikutnya.
            security.AddAccessRule(new PipeAccessRule(
                new SecurityIdentifier(WellKnownSidType.NetworkSid, null),
                PipeAccessRights.FullControl,
                AccessControlType.Deny));
            security.AddAccessRule(new PipeAccessRule(
                new SecurityIdentifier(WellKnownSidType.LocalSystemSid, null),
                PipeAccessRights.FullControl,
                AccessControlType.Allow));
            security.AddAccessRule(new PipeAccessRule(
                new SecurityIdentifier(WellKnownSidType.BuiltinAdministratorsSid, null),
                PipeAccessRights.FullControl,
                AccessControlType.Allow));
            if (_config.UserSid.Length > 0)
            {
                try
                {
                    SecurityIdentifier sid = new SecurityIdentifier(_config.UserSid);
                    security.AddAccessRule(new PipeAccessRule(
                        sid,
                        PipeAccessRights.ReadWrite,
                        AccessControlType.Allow));
                }
                catch (Exception ex)
                {
                    BrokerLog.Write("user_sid tidak valid: " + ex.Message);
                }
            }

            return new NamedPipeServerStream(
                _config.PipeName,
                PipeDirection.InOut,
                16,
                PipeTransmissionMode.Byte,
                PipeOptions.WriteThrough,
                1024 * 1024,
                1024 * 1024,
                security);
        }

        private void HandleClient(NamedPipeServerStream pipe)
        {
            BinaryReader reader = new BinaryReader(pipe, Encoding.UTF8, true);
            BinaryWriter writer = new BinaryWriter(pipe, Encoding.UTF8, true);
            try
            {
                byte[] magic = ReadExact(reader, 4);
                ushort version = reader.ReadUInt16();
                ushort op = reader.ReadUInt16();
                if (!BytesEqual(magic, Magic) || version != Version || op != OpHello)
                {
                    WriteHandshakeError(writer, "handshake tidak valid");
                    return;
                }
                uint pathLen = reader.ReadUInt32();
                if (pathLen == 0 || pathLen > 4096)
                {
                    WriteHandshakeError(writer, "path handshake tidak valid");
                    return;
                }
                ulong offset = reader.ReadUInt64();
                ulong size = reader.ReadUInt64();
                bool writable = reader.ReadByte() != 0;
                byte[] pathBytes = ReadExact(reader, (int)pathLen);
                string path = Encoding.UTF8.GetString(pathBytes);

                AllowEntry entry = FindAllowed(path, offset, size);
                if (entry == null)
                {
                    BrokerLog.Write("ditolak: " + path + " offset=" + offset
                        + " size=" + size + " writable=" + writable);
                    WriteHandshakeError(writer, "sumber tidak diizinkan oleh broker.ini");
                    return;
                }

                if (writable)
                {
                    _ioLock.EnterWriteLock();
                }
                else
                {
                    _ioLock.EnterReadLock();
                }
                try
                {
                    using (RawDevice device = new RawDevice(entry.Device, entry.Offset, entry.Size, writable))
                    {
                        BrokerLog.Write("client terhubung: " + entry.Device
                        + " offset=" + entry.Offset + " size=" + entry.Size
                        + " writable=" + writable);
                    writer.Write((uint)0);
                    writer.Write((uint)device.SectorSize);
                    writer.Write(MaxChunk);
                    WriteString(writer, "");
                    writer.Flush();

                    while (!_stop)
                    {
                        byte[] reqMagic;
                        try
                        {
                            reqMagic = ReadExact(reader, 4);
                        }
                        catch (EndOfStreamException)
                        {
                            break;
                        }
                        catch (IOException)
                        {
                            break;
                        }
                        ushort reqVersion = reader.ReadUInt16();
                        ushort reqOp = reader.ReadUInt16();
                        if (!BytesEqual(reqMagic, Magic) || reqVersion != Version)
                        {
                            WriteError(writer, "request tidak valid");
                            break;
                        }

                        if (reqOp == OpRead)
                        {
                            uint length = reader.ReadUInt32();
                            ulong readOffset = reader.ReadUInt64();
                            if (length > MaxChunk || !InRange(readOffset, length, entry.Size))
                            {
                                WriteError(writer, "read di luar batas");
                                continue;
                            }
                            try
                            {
                                byte[] data = device.Read(readOffset, length);
                                writer.Write((uint)0);
                                writer.Write((uint)data.Length);
                                writer.Write(data);
                                writer.Flush();
                            }
                            catch (Exception ex)
                            {
                                WriteError(writer, ex.Message);
                            }
                        }
                        else if (reqOp == OpWrite)
                        {
                            uint length = reader.ReadUInt32();
                            ulong writeOffset = reader.ReadUInt64();
                            if (length > MaxChunk || !InRange(writeOffset, length, entry.Size))
                            {
                                WriteError(writer, "write di luar batas");
                                continue;
                            }
                            if (!writable)
                            {
                                WriteError(writer, "device dibuka read-only");
                                continue;
                            }
                            byte[] data = ReadExact(reader, (int)length);
                            try
                            {
                                device.Write(writeOffset, data);
                                WriteOk(writer);
                            }
                            catch (Exception ex)
                            {
                                WriteError(writer, ex.Message);
                            }
                        }
                        else if (reqOp == OpFlush)
                        {
                            try
                            {
                                device.Flush();
                                WriteOk(writer);
                            }
                            catch (Exception ex)
                            {
                                WriteError(writer, ex.Message);
                            }
                        }
                        else
                        {
                            WriteError(writer, "op tidak dikenal");
                            break;
                        }
                    }
                    }
                }
                finally
                {
                    if (writable)
                    {
                        _ioLock.ExitWriteLock();
                    }
                    else
                    {
                        _ioLock.ExitReadLock();
                    }
                }
            }
            catch (Exception ex)
            {
                if (!_stop)
                {
                    BrokerLog.Write("handshake/client error: " + ex.Message);
                }
            }
        }

        private AllowEntry FindAllowed(string path, ulong offset, ulong size)
        {
            foreach (AllowEntry entry in _config.Allowed)
            {
                if (!string.Equals(entry.Device, path, StringComparison.OrdinalIgnoreCase))
                {
                    continue;
                }
                if (entry.Offset != offset)
                {
                    continue;
                }
                if (entry.Size != size)
                {
                    continue;
                }
                return entry;
            }
            return null;
        }

        private static bool InRange(ulong offset, uint length, ulong size)
        {
            if (offset > size)
            {
                return false;
            }
            return (ulong)length <= size - offset;
        }

        private static byte[] ReadExact(BinaryReader reader, int length)
        {
            byte[] data = reader.ReadBytes(length);
            if (data.Length != length)
            {
                throw new EndOfStreamException("data terpotong");
            }
            return data;
        }

        private static bool BytesEqual(byte[] left, byte[] right)
        {
            if (left.Length != right.Length)
            {
                return false;
            }
            for (int i = 0; i < left.Length; i++)
            {
                if (left[i] != right[i])
                {
                    return false;
                }
            }
            return true;
        }

        private static void WriteString(BinaryWriter writer, string message)
        {
            byte[] bytes = Encoding.UTF8.GetBytes(message);
            writer.Write((uint)bytes.Length);
            if (bytes.Length > 0)
            {
                writer.Write(bytes);
            }
        }

        private static void WriteOk(BinaryWriter writer)
        {
            writer.Write((uint)0);
            writer.Write((uint)0);
            writer.Flush();
        }

        private static void WriteError(BinaryWriter writer, string message)
        {
            writer.Write((uint)2);
            WriteString(writer, message);
            writer.Flush();
        }

        private static void WriteHandshakeError(BinaryWriter writer, string message)
        {
            // Handshake response selalu: status, sectorSize, maxChunk, string.
            writer.Write((uint)2);
            writer.Write((uint)0);
            writer.Write((uint)0);
            WriteString(writer, message);
            writer.Flush();
        }
    }

    internal sealed class RawDevice : IDisposable
    {
        private static readonly IntPtr InvalidHandle = new IntPtr(-1);
        private const uint GenericRead = 0x80000000;
        private const uint GenericWrite = 0x40000000;
        private const uint FileShareRead = 0x00000001;
        private const uint FileShareWrite = 0x00000002;
        private const uint OpenExisting = 3;
        private const uint FileBegin = 0;
        private const uint IoctlDiskGetDriveGeometryEx = 0x000700A0;
        private const uint IoctlDiskGetLengthInfo = 0x0007405C;

        private IntPtr _handle = InvalidHandle;
        private readonly ulong _partitionOffset;
        private readonly ulong _partitionSize;
        private readonly uint _sectorSize;
        private readonly ulong _diskSize;
        private readonly bool _writable;

        public RawDevice(string path, ulong partitionOffset, ulong partitionSize, bool writable)
        {
            _partitionOffset = partitionOffset;
            _partitionSize = partitionSize;
            _writable = writable;

            uint access = GenericRead | (writable ? GenericWrite : 0);
            _handle = CreateFileW(
                path,
                access,
                FileShareRead | FileShareWrite,
                IntPtr.Zero,
                OpenExisting,
                0,
                IntPtr.Zero);
            if (_handle == InvalidHandle)
            {
                throw new Win32Exception(Marshal.GetLastWin32Error(), "gagal membuka " + path);
            }

            _sectorSize = QuerySectorSize(_handle);
            _diskSize = QueryDiskSize(_handle);
            if (_sectorSize == 0
                || (partitionOffset % _sectorSize) != 0
                || (partitionSize % _sectorSize) != 0)
            {
                Dispose();
                throw new IOException(
                    "offset/size partisi harus kelipatan sector (" + _sectorSize + ")");
            }
            if (_diskSize > 0
                && (partitionOffset > _diskSize
                    || partitionSize > _diskSize - partitionOffset))
            {
                Dispose();
                throw new IOException("partisi melebihi ukuran device");
            }
        }

        public uint SectorSize
        {
            get { return _sectorSize; }
        }

        public bool Writable
        {
            get { return _writable; }
        }

        public byte[] Read(ulong offset, uint length)
        {
            if (!InRange(offset, length))
            {
                throw new IOException("read di luar partisi");
            }
            if (length == 0)
            {
                return new byte[0];
            }

            ulong absolute = _partitionOffset + offset;
            ulong alignStart = (absolute / _sectorSize) * _sectorSize;
            ulong alignEnd = ((absolute + length + _sectorSize - 1) / _sectorSize) * _sectorSize;
            ulong partitionEnd = _partitionOffset + _partitionSize;
            if (alignEnd > partitionEnd)
            {
                alignEnd = partitionEnd;
            }

            byte[] raw = ReadAligned(alignStart, (uint)(alignEnd - alignStart));
            int trim = (int)(absolute - alignStart);
            if (trim + (int)length > raw.Length)
            {
                throw new IOException("short read dari device");
            }
            byte[] result = new byte[(int)length];
            Array.Copy(raw, trim, result, 0, (int)length);
            return result;
        }

        public void Write(ulong offset, byte[] data)
        {
            if (!_writable)
            {
                throw new IOException("device dibuka read-only");
            }
            if (!InRange(offset, (uint)data.Length))
            {
                throw new IOException("write di luar partisi");
            }
            if (data.Length == 0)
            {
                return;
            }

            ulong absolute = _partitionOffset + offset;
            ulong alignStart = (absolute / _sectorSize) * _sectorSize;
            ulong alignEnd = ((absolute + (ulong)data.Length + _sectorSize - 1) / _sectorSize) * _sectorSize;
            ulong partitionEnd = _partitionOffset + _partitionSize;
            if (alignEnd > partitionEnd)
            {
                throw new IOException("alignment write melewati akhir partisi");
            }

            if (alignStart == absolute && alignEnd == absolute + (ulong)data.Length)
            {
                WriteAligned(absolute, data);
            }
            else
            {
                byte[] existing = ReadAligned(alignStart, (uint)(alignEnd - alignStart));
                int trim = (int)(absolute - alignStart);
                Array.Copy(data, 0, existing, trim, data.Length);
                WriteAligned(alignStart, existing);
            }
        }

        public void Flush()
        {
            if (!FlushFileBuffers(_handle))
            {
                throw new Win32Exception(Marshal.GetLastWin32Error(), "FlushFileBuffers gagal");
            }
        }

        private bool InRange(ulong offset, uint length)
        {
            if (offset > _partitionSize)
            {
                return false;
            }
            return (ulong)length <= _partitionSize - offset;
        }

        private byte[] ReadAligned(ulong offset, uint length)
        {
            byte[] buffer = new byte[(int)length];
            long newPos;
            if (!SetFilePointerEx(_handle, (long)offset, out newPos, FileBegin))
            {
                throw new Win32Exception(Marshal.GetLastWin32Error(), "SetFilePointerEx gagal");
            }
            uint read;
            if (!ReadFile(_handle, buffer, length, out read, IntPtr.Zero))
            {
                throw new Win32Exception(Marshal.GetLastWin32Error(), "ReadFile gagal");
            }
            if (read != length)
            {
                throw new IOException("short read: " + read + " dari " + length);
            }
            return buffer;
        }

        private void WriteAligned(ulong offset, byte[] data)
        {
            long newPos;
            if (!SetFilePointerEx(_handle, (long)offset, out newPos, FileBegin))
            {
                throw new Win32Exception(Marshal.GetLastWin32Error(), "SetFilePointerEx gagal");
            }
            uint written;
            if (!WriteFile(_handle, data, (uint)data.Length, out written, IntPtr.Zero))
            {
                throw new Win32Exception(Marshal.GetLastWin32Error(), "WriteFile gagal");
            }
            if (written != (uint)data.Length)
            {
                throw new IOException("short write: " + written + " dari " + data.Length);
            }
        }

        private static uint QuerySectorSize(IntPtr handle)
        {
            byte[] buffer = new byte[256];
            uint returned;
            bool ok = DeviceIoControl(
                handle,
                IoctlDiskGetDriveGeometryEx,
                IntPtr.Zero,
                0,
                buffer,
                (uint)buffer.Length,
                out returned,
                IntPtr.Zero);
            if (ok && returned >= 24)
            {
                uint value = BitConverter.ToUInt32(buffer, 20);
                if (value == 512 || value == 1024 || value == 2048 || value == 4096)
                {
                    return value;
                }
            }
            return 512;
        }

        private static ulong QueryDiskSize(IntPtr handle)
        {
            long size;
            if (GetFileSizeEx(handle, out size) && size > 0)
            {
                return (ulong)size;
            }
            long length;
            uint returned;
            bool ok = DeviceIoControl(
                handle,
                IoctlDiskGetLengthInfo,
                IntPtr.Zero,
                0,
                out length,
                (uint)sizeof(long),
                out returned,
                IntPtr.Zero);
            if (ok && length > 0)
            {
                return (ulong)length;
            }
            return 0;
        }

        public void Dispose()
        {
            if (_handle != InvalidHandle)
            {
                CloseHandle(_handle);
                _handle = InvalidHandle;
            }
        }

        [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr CreateFileW(
            string lpFileName,
            uint dwDesiredAccess,
            uint dwShareMode,
            IntPtr lpSecurityAttributes,
            uint dwCreationDisposition,
            uint dwFlagsAndAttributes,
            IntPtr hTemplateFile);

        [DllImport("kernel32", SetLastError = true)]
        private static extern bool ReadFile(
            IntPtr hFile,
            [Out] byte[] lpBuffer,
            uint nNumberOfBytesToRead,
            out uint lpNumberOfBytesRead,
            IntPtr lpOverlapped);

        [DllImport("kernel32", SetLastError = true)]
        private static extern bool WriteFile(
            IntPtr hFile,
            [In] byte[] lpBuffer,
            uint nNumberOfBytesToWrite,
            out uint lpNumberOfBytesWritten,
            IntPtr lpOverlapped);

        [DllImport("kernel32", SetLastError = true)]
        private static extern bool SetFilePointerEx(
            IntPtr hFile,
            long liDistanceToMove,
            out long lpNewFilePointer,
            uint dwMoveMethod);

        [DllImport("kernel32", SetLastError = true)]
        private static extern bool FlushFileBuffers(IntPtr hFile);

        [DllImport("kernel32", SetLastError = true)]
        private static extern bool CloseHandle(IntPtr hObject);

        [DllImport("kernel32", SetLastError = true)]
        private static extern bool GetFileSizeEx(IntPtr hFile, out long lpFileSize);

        [DllImport("kernel32", SetLastError = true)]
        private static extern bool DeviceIoControl(
            IntPtr hDevice,
            uint dwIoControlCode,
            IntPtr lpInBuffer,
            uint nInBufferSize,
            byte[] lpOutBuffer,
            uint nOutBufferSize,
            out uint lpBytesReturned,
            IntPtr lpOverlapped);

        [DllImport("kernel32", SetLastError = true)]
        private static extern bool DeviceIoControl(
            IntPtr hDevice,
            uint dwIoControlCode,
            IntPtr lpInBuffer,
            uint nInBufferSize,
            out long lpOutBuffer,
            uint nOutBufferSize,
            out uint lpBytesReturned,
            IntPtr lpOverlapped);
    }
}
