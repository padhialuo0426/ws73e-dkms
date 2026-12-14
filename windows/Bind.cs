// SPDX-License-Identifier: GPL-2.0-only
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.IO;

namespace WS73E
{
    // Explicit per-device selection of the Microsoft inbox USBDevice driver.
    public static class Bind
    {
        [StructLayout(LayoutKind.Sequential)]
        struct Device
        {
            public int Size;
            public Guid ClassId;
            public uint DevInst;
            public IntPtr Reserved;
        }

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        struct InstallParams
        {
            public int Size, Flags, FlagsEx;
            public IntPtr Parent, Handler, Context, Queue, ClassReserved;
            public uint Reserved;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 260)] public string DriverPath;
        }

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        struct Driver
        {
            public int Size, Type;
            public IntPtr Reserved;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string Description;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string Manufacturer;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string Provider;
            public long Date, Version;
        }

        const int ClassDriver = 1;
        const int EnumSingleInf = 0x10000;
        [DllImport("setupapi.dll", SetLastError=true)]
        static extern IntPtr SetupDiCreateDeviceInfoList(IntPtr cls, IntPtr hwnd);
        [DllImport("setupapi.dll", SetLastError=true, CharSet=CharSet.Unicode)]
        static extern bool SetupDiOpenDeviceInfo(IntPtr set, string instance, IntPtr hwnd, int flags, ref Device device);
        [DllImport("setupapi.dll", SetLastError=true, CharSet=CharSet.Unicode)]
        static extern bool SetupDiGetDeviceInstallParams(IntPtr set, IntPtr device, ref InstallParams paramsData);
        [DllImport("setupapi.dll", SetLastError=true, CharSet=CharSet.Unicode)]
        static extern bool SetupDiSetDeviceInstallParams(IntPtr set, IntPtr device, ref InstallParams paramsData);
        [DllImport("setupapi.dll", SetLastError=true)]
        static extern bool SetupDiBuildDriverInfoList(IntPtr set, IntPtr device, int type);
        [DllImport("setupapi.dll", SetLastError=true, CharSet=CharSet.Unicode)]
        static extern bool SetupDiEnumDriverInfo(IntPtr set, ref Device device, int type, int index, ref Driver driver);
        [DllImport("setupapi.dll", SetLastError=true, CharSet=CharSet.Unicode)]
        static extern bool SetupDiGetDriverInfoDetail(IntPtr set, ref Device device, ref Driver driver, IntPtr info, int capacity, out int needed);

        // SP_DRVINFO_DETAIL_DATA_W has a variable-length hardware ID on x64.
        static bool GenericWinUsb(IntPtr set, ref Device dev, ref Driver driver)
        {
            const int capacity = 8192;
            IntPtr detail = Marshal.AllocHGlobal(capacity);
            try
            {
                int needed;
                // 32 bytes before SectionName, 768 + 4 UTF-16 code units, one ID character, aligned to 8.
                Marshal.WriteInt32(detail, 1584);
                Check(SetupDiGetDriverInfoDetail(set, ref dev, ref driver, detail, capacity, out needed), "Driver details");
                string section = Marshal.PtrToStringUni(IntPtr.Add(detail, 32));
                return String.Equals(section, "WINUSB", StringComparison.OrdinalIgnoreCase);
            }
            finally { Marshal.FreeHGlobal(detail); }
        }

        [DllImport("newdev.dll", SetLastError=true)]
        static extern bool DiInstallDevice(IntPtr hwnd, IntPtr set, ref Device device, ref Driver driver, int flags, out bool reboot);
        [DllImport("setupapi.dll")]
        static extern bool SetupDiDestroyDeviceInfoList(IntPtr set);

        static void Check(bool ok, string name)
        {
            if (!ok)
            {
                int error = Marshal.GetLastWin32Error();
                throw new Win32Exception(error, name + " (Win32 " + error + ")");
            }
        }

        public static void Install(string instance)
        {
            if (!instance.StartsWith(@"USB\VID_FFFF&PID_3733\", StringComparison.OrdinalIgnoreCase))
                throw new ArgumentException("Unexpected device");
            IntPtr set = SetupDiCreateDeviceInfoList(IntPtr.Zero, IntPtr.Zero);
            Check(set != new IntPtr(-1), "USB enumeration");
            try
            {
                Device dev = new Device { Size = Marshal.SizeOf(typeof(Device)) };
                var options = new InstallParams { Size = Marshal.SizeOf(typeof(InstallParams)) };
                Check(SetupDiGetDeviceInstallParams(set, IntPtr.Zero, ref options), "Get install flags");
                options.Flags |= EnumSingleInf;
                options.FlagsEx |= 0x800; // DI_FLAGSEX_ALLOWEXCLUDEDDRVS
                options.DriverPath = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows), @"INF\winusb.inf");
                Check(SetupDiSetDeviceInstallParams(set, IntPtr.Zero, ref options), "Set INF");
                Check(SetupDiBuildDriverInfoList(set, IntPtr.Zero, ClassDriver), "Enumerate WinUSB drivers");
                Check(SetupDiOpenDeviceInfo(set, instance, IntPtr.Zero, 2, ref dev), "Inherit class driver list");
                Driver driver = new Driver { Size = Marshal.SizeOf(typeof(Driver)) };
                for (int j = 0; SetupDiEnumDriverInfo(set, ref dev, ClassDriver, j, ref driver); j++)
                {
                    if (!GenericWinUsb(set, ref dev, ref driver)) continue;
                    bool reboot;
                    Check(DiInstallDevice(IntPtr.Zero, set, ref dev, ref driver, 0, out reboot), "DiInstallDevice");
                    if (reboot) throw new InvalidOperationException("Windows requested a restart.");
                    return;
                }
                throw new IOException("No generic WinUSB driver in winusb.inf");
            }
            finally { SetupDiDestroyDeviceInfoList(set); }
        }
    }
}
