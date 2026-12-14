// SPDX-License-Identifier: GPL-2.0-only
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

namespace WS73E
{
    public sealed partial class Dongle : IDisposable
    {
        [StructLayout(LayoutKind.Sequential, Pack=1)]
        struct Descriptor
        {
            public byte Length, Type, Number, Alternate, Endpoints, Class, Subclass, Protocol, Name;
        }
        [StructLayout(LayoutKind.Sequential)]
        struct Pipe
        {
            public int Type;
            public byte Id;
            public ushort PacketSize;
            public byte Interval;
        }
        [StructLayout(LayoutKind.Sequential, Pack=1)]
        struct Setup
        {
            public byte RequestType, Request;
            public ushort Value, Index, Length;
        }
        [DllImport("cfgmgr32.dll", CharSet=CharSet.Unicode)]
        static extern int CM_Get_Device_Interface_List_SizeW(out int size, ref Guid guid, string id, uint flags);
        [DllImport("cfgmgr32.dll", CharSet=CharSet.Unicode)]
        static extern int CM_Get_Device_Interface_ListW(ref Guid guid, string id, [Out] char[] data, int size, uint flags);
        [DllImport("kernel32.dll", SetLastError=true, CharSet=CharSet.Unicode)]
        static extern SafeFileHandle CreateFile(string path, uint access, uint share, IntPtr security, int creation, uint flags, IntPtr template);
        [DllImport("winusb.dll", SetLastError=true)]
        static extern bool WinUsb_Initialize(SafeFileHandle handle, out IntPtr usb);
        [DllImport("winusb.dll")]
        static extern bool WinUsb_Free(IntPtr usb);
        [DllImport("winusb.dll", SetLastError=true)]
        static extern bool WinUsb_QueryInterfaceSettings(IntPtr usb, byte alt, out Descriptor desc);
        [DllImport("winusb.dll", SetLastError=true)]
        static extern bool WinUsb_QueryPipe(IntPtr usb, byte alt, byte index, out Pipe pipe);
        [DllImport("winusb.dll", SetLastError=true)]
        static extern bool WinUsb_SetPipePolicy(IntPtr usb, byte ep, int policy, int size, ref int value);
        [DllImport("winusb.dll", SetLastError=true)]
        static extern bool WinUsb_WritePipe(IntPtr usb, byte ep, byte[] data, int size, out int sent, IntPtr ov);
        [DllImport("winusb.dll", SetLastError=true)]
        static extern bool WinUsb_ReadPipe(IntPtr usb, byte ep, [Out] byte[] data, int size, out int count, IntPtr ov);
        [DllImport("winusb.dll", SetLastError=true)]
        static extern bool WinUsb_ControlTransfer(IntPtr usb, Setup setup, byte[] data, int size, out int count, IntPtr ov);

        SafeFileHandle file;
        IntPtr usb;
        public bool Bootloader { get; private set; }
        public static string[] Paths()
        {
            Guid guid = new Guid("a5dcbf10-6530-11d2-901f-00c04fb951ed");
            int size;
            int status = CM_Get_Device_Interface_List_SizeW(out size, ref guid, null, 0);
            if (status != 0) throw new IOException("USB list size: " + status);
            var data = new char[size];
            status = CM_Get_Device_Interface_ListW(ref guid, null, data, size, 0);
            if (status != 0) throw new IOException("USB list: " + status);
            var paths = new List<string>();
            foreach (var path in new string(data).Split('\0'))
                if (path.StartsWith(@"\\?\usb#vid_ffff&pid_3733#", StringComparison.OrdinalIgnoreCase))
                    paths.Add(path);
            paths.Sort(StringComparer.OrdinalIgnoreCase);
            return paths.ToArray();
        }

        static void Check(bool ok, string operation)
        {
            if (!ok)
            {
                int error = Marshal.GetLastWin32Error();
                throw new Win32Exception(error, operation + " (Win32 " + error + ")");
            }
        }

        public Dongle(string path)
        {
            if (Array.IndexOf(Paths(), path) < 0) throw new IOException("WS73E unavailable");
            file = CreateFile(path, 0xc0000000, 0, IntPtr.Zero, 3, 0x40000000, IntPtr.Zero);
            try
            {
                Check(!file.IsInvalid, "Open WS73E");
                Check(WinUsb_Initialize(file, out usb), "WinUSB initialize");
                Descriptor d;
                Check(WinUsb_QueryInterfaceSettings(usb, 0, out d), "USB descriptor");
                Bootloader = d.Endpoints == 2;
                if (d.Number != 0 || (!Bootloader && d.Endpoints != 5))
                    throw new IOException("Unexpected USB interface");
                var required = new HashSet<byte> { 1, 0x81 };
                if (!Bootloader) required.UnionWith(new byte[] { 2, 0x82, 0x83 });
                for (byte i = 0; i < d.Endpoints; i++)
                {
                    Pipe ep;
                    Check(WinUsb_QueryPipe(usb, 0, i, out ep), "USB endpoint");
                    if (!required.Remove(ep.Id) || ep.Type != (ep.Id == 0x83 ? 3 : 2))
                        throw new IOException("Unexpected endpoint " + ep.Id);
                    int timeout = ep.Id == 0x83 ? 350 : 1200;
                    Check(WinUsb_SetPipePolicy(usb, ep.Id, 3, 4, ref timeout), "USB timeout");
                    if (ep.Id == 1 && !Bootloader)
                    {
                        int terminate = 1;
                        Check(WinUsb_SetPipePolicy(usb, ep.Id, 1, 1, ref terminate), "USB short packet");
                    }
                }
            }
            catch { Dispose(); throw; }
        }
        public void Dispose()
        {
            if (usb != IntPtr.Zero) WinUsb_Free(usb);
            usb = IntPtr.Zero;
            file.Dispose();
        }
        void Write(byte[] data)
        {
            int sent;
            Check(WinUsb_WritePipe(usb, 1, data, data.Length, out sent, IntPtr.Zero), "Bulk OUT");
            if (sent != data.Length) throw new IOException("Short USB write");
        }
        byte[] Read(byte ep, int capacity)
        {
            var data = new byte[capacity];
            int count = ReadInto(ep, data);
            Array.Resize(ref data, count);
            return data;
        }

        int ReadInto(byte ep, byte[] data)
        {
            int count;
            if (!WinUsb_ReadPipe(usb, ep, data, data.Length, out count, IntPtr.Zero))
            {
                int error = Marshal.GetLastWin32Error();
                if (error == 121) throw new TimeoutException("USB read timeout");
                throw new Win32Exception(error, "Read endpoint " + ep + " (Win32 " + error + ")");
            }
            return count;
        }
        void Control(byte action)
        {
            int count;
            var setup = new Setup { RequestType = 0x21, Length = 4 };
            Check(WinUsb_ControlTransfer(usb, setup, BitConverter.GetBytes((int)action), 4, out count, IntPtr.Zero), "Radio control");
            if (count != 4) throw new IOException("Short control transfer");
        }
    }
}
