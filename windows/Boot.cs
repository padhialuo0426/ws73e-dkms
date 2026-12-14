// SPDX-License-Identifier: GPL-2.0-only
using System;
using System.IO;
using System.Text;
using System.Security.Cryptography;
using System.Threading;
using System.Diagnostics;

namespace WS73E
{
    public sealed partial class Dongle
    {
        // Same volatile USB E profile and file boundaries as ws73e-boot.c.
        static readonly uint[,] Registers = {
            {0x40017750, 0x33}, {0x40017790, 0}, {0x40017794, 0}, {0x4001775c, 0x430000},
            {0x40017760, 0x438000}, {0x40017750, 0x3f}, {0x40017750, 0x2f}, {0x40017798, 0},
            {0x40017764, 0x440000}, {0x40017750, 0x3f}, {0x40019414, 1}, {0x40019408, 0x083c}
        };

        void Exchange(byte[] request, string expected)
        {
            Write(request);
            string response = Encoding.ASCII.GetString(Read(0x81, 512));
            if (!response.StartsWith(expected, StringComparison.Ordinal))
                throw new IOException("ROM expected " + expected);
        }

        static byte[] Image(string folder, string name, string digest, int max)
        {
            var bytes = File.ReadAllBytes(Path.Combine(folder, name));
            using (var sha = SHA256.Create())
            {
                string hash = BitConverter.ToString(sha.ComputeHash(bytes)).Replace("-", "");
                if (!hash.Equals(digest, StringComparison.OrdinalIgnoreCase) || bytes.Length <= 64 || bytes.Length > max + 64)
                    throw new InvalidDataException("Invalid firmware: " + name);
            }
            return bytes;
        }

        void Upload(int address, byte[] image)
        {
            int size = image.Length - 64;
            for (int offset = 0; offset < size; )
            {
                int count = Math.Min(32768, size - offset);
                bool last = offset + count == size;
                int stage = offset == 0 ? (last ? 3 : 0) : (last ? 2 : 1);
                string command = String.Format("FILES 1 0x{0:x} 0x{1:x} 0x{2:x} ", address + offset, count, stage);
                Exchange(Encoding.ASCII.GetBytes(command), "READY");
                Thread.Sleep(5);
                var block = new byte[count];
                Buffer.BlockCopy(image, offset + 64, block, 0, count);
                Exchange(block, "FILES OK");
                offset += count;
            }
        }

        void Boot(string folder)
        {
            var main = Image(folder, "ws73.bin", "7fe985457cffab011c49ecef2d5e973c63b5d0bde29eaeeeec54fb5be3e4a633", 0x30000);
            var wifi = Image(folder, "wifi_cali.bin", "c22a77c7323bea46ed8e6c10f105a3a4f3168a40888b3361324aeee3fcab73b4", 32768);
            var btc = Image(folder, "btc_cali.bin", "93a2d1a944a762c47ac11932f3dc32dc3cf77959cc5e0e2038cc97b027e8cb0c", 32768);
            for (int i = 0; i < Registers.GetLength(0); i++)
            {
                string command = String.Format("WRITEM 4 0x{0:x} {1} ", Registers[i, 0], Registers[i, 1]);
                Exchange(Encoding.ASCII.GetBytes(command), "WRITEM OK");
            }
            Upload(0x400000, main);
            Upload(0x430000, wifi);
            Upload(0x440000, btc);
            Write(Encoding.ASCII.GetBytes("QUIT "));
        }

        public static Dongle Open(string path, string firmware)
        {
            var device = new Dongle(path);
            if (!device.Bootloader) return device;
            using (device) device.Boot(firmware);
            Console.WriteLine("Firmware transferred. Waiting for USB reconnect...");
            var timer = Stopwatch.StartNew();
            while (timer.ElapsedMilliseconds < 12000)
            {
                Thread.Sleep(200);
                try { device = new Dongle(path); }
                catch (IOException) { continue; }
                catch (System.ComponentModel.Win32Exception) { continue; }
                if (!device.Bootloader) return device;
                device.Dispose();
            }
            throw new TimeoutException("Waiting for WS73E runtime on original USB path");
        }
    }
}
