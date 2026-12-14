// SPDX-License-Identifier: GPL-2.0-only
using System;
using System.IO;
using WS73E;

class Program
{
    static void Probe(Dongle d, bool sle)
    {
        d.Radio(sle, true);
        try
        {
            if (sle)
            {
                if (d.Dli(0x0406, new byte[0]).Length != 6) throw new IOException("SLE address length");
                d.Dli(0x0408, new byte[0]);
                Console.WriteLine("SLE address + reset OK");
            }
            else
            {
                d.Hci(0x0c03);
                if (d.Hci(0x1001).Length != 8 || d.Hci(0x1009).Length != 6) throw new IOException("BLE identity length");
                var features = d.Hci(0x1003); // Read Local Supported Features, page 0
                if (features.Length != 8) throw new IOException("HCI features length");
                Console.WriteLine("HCI probe OK, LE={0}, BR/EDR={1}",
                    (features[4] & 0x40) != 0, (features[4] & 0x20) == 0);
            }
        }
        finally { d.Radio(sle, false); }
    }

    static int Main(string[] args)
    {
        try
        {
            string action = args.Length > 0 ? args[0] : "list";
            string[] devices = Dongle.Paths();
            Console.WriteLine("WS73E count: " + devices.Length);
            string folder = AppDomain.CurrentDomain.BaseDirectory;
            if (!File.Exists(Path.Combine(folder, "ws73.bin")))
                folder = Path.GetFullPath(Path.Combine(folder, "..", "firmware", "ws73e"));
            if (action == "stress" || action == "coex" || action == "pair" || action == "sle" || action == "ble")
            {
                if (devices.Length < 2) throw new IOException("Two WS73E dongles required");
                bool bleFirst = (action == "coex" || action == "stress") && args.Length > 1 && args[1] == "--ble-first";
                int start = bleFirst ? 2 : 1;
                int seconds = 0, window = 3;
                if (action == "stress")
                {
                    if (start < args.Length && args[start] == "--window")
                    {
                        start++;
                        if (start >= args.Length || !Int32.TryParse(args[start++], out window) || window < 1 || window > 6)
                            throw new ArgumentException("Window must be 1..6 packets per direction");
                    }
                    if (start >= args.Length || !Int32.TryParse(args[start++], out seconds) || seconds < 1 || seconds > 86400)
                        throw new ArgumentException("stress [--ble-first] [--window n] seconds [server client], 1..86400 seconds");
                }
                int first = 0, second = 1;
                if (args.Length == start + 2)
                {
                    first = Int32.Parse(args[start]);
                    second = Int32.Parse(args[start + 1]);
                }
                if ((args.Length != start && args.Length != start + 2) || first == second ||
                    first < 0 || second < 0 || first >= devices.Length || second >= devices.Length)
                    throw new ArgumentException("Specify two different device indices");
                Console.WriteLine("Server #{0}, client #{1}", first, second);
                using (var a = Dongle.Open(devices[first], folder))
                using (var b = Dongle.Open(devices[second], folder))
                {
                    if (action == "coex" || action == "stress") PairTest.Coexist(a, b, bleFirst, seconds, window);
                    else
                    {
                        if (action != "ble") PairTest.Run(a, b, true);
                        if (action != "sle") PairTest.Run(a, b, false);
                    }
                }
                return 0;
            }
            if (action != "list" && action != "probe" && action != "boot")
                throw new ArgumentException("ws73e.exe list|boot|probe|pair|sle|ble|coex|stress [--ble-first] [server client]");
            for (int i = 0; i < devices.Length; i++)
            {
                using (var d = action == "list" ? new Dongle(devices[i]) : Dongle.Open(devices[i], folder))
                {
                    Console.WriteLine("#{0}: {1}", i, d.Bootloader ? "ROM" : "runtime");
                    if (action == "probe")
                    {
                        Probe(d, true);
                        Probe(d, false);
                    }
                }
            }
            return devices.Length == 0 ? 1 : 0;
        }
        catch (Exception e) { Console.Error.WriteLine(e.Message); return 1; }
    }
}
