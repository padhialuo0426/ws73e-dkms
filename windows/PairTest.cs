// SPDX-License-Identifier: GPL-2.0-only
using System;
using System.IO;
using System.Linq;
using System.Security.Cryptography;

namespace WS73E
{
    // Small unencrypted, unfragmented SSAP and ATT exchanges, matching test/ on Linux.
    internal sealed partial class PairTest
    {
        readonly Dongle radio;
        readonly bool sle;
        readonly byte[] address;
        int handle = -1;

        static byte[] RandomBytes(int count)
        {
            var result = new byte[count];
            using (var random = RandomNumberGenerator.Create()) random.GetBytes(result);
            return result;
        }

        static bool EqualAt(byte[] packet, int offset, byte[] field)
        {
            return packet.Skip(offset).Take(field.Length).SequenceEqual(field);
        }

        PairTest(Dongle device, bool useSle)
        {
            radio = device;
            sle = useSle;
            if (sle)
            {
                address = radio.Dli(0x0406, new byte[0]);
                if (address.Length != 6) throw new InvalidDataException("SLE address");
            }
            else
            {
                radio.Hci(0x0c03);
                // Use a fresh static random LE address, independent of the firmware's default.
                address = RandomBytes(6);
                address[5] |= 0xc0;
                radio.Hci(0x2005, address);
                radio.Hci(0x0c01, 0x10, 0, 0, 0, 0, 0, 0, 0x20);
                radio.Hci(0x2001, 1, 0, 0, 0, 0, 0, 0, 0);
            }
        }

        void Advertise(bool bleActive)
        {
            if (sle)
            {
                var settings = new byte[49];
                // At 200 slots each announcement repeats at one of two phases
                // of the 50 ms BLE link (400 slots). 211 walks through all phases.
                byte interval = bleActive ? (byte)211 : (byte)200;
                new byte[] {1, 3, 0, interval, 0, 0, interval, 0, 0, 7}.CopyTo(settings, 0);
                address.CopyTo(settings, 12);
                settings[25] = 0x7f;
                settings[34] = 1;
                new byte[] {100, 0, 100, 0, 0, 0, 244, 1}.CopyTo(settings, 37);
                radio.Dli(0x0c02, settings);
                radio.Dli(0x0c03, new byte[] {1, 3, 5, 4, 9, 87, 73, 78});
                radio.Dli(0x0c05, new byte[] {1, 1, 0, 0, 0});
            }
            else
            {
                radio.Hci(0x2006, 48, 0, 64, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 7, 0);
                var data = new byte[32];
                new byte[] {3, 2, 1, 6}.CopyTo(data, 0);
                radio.Hci(0x2008, data);
                radio.Hci(0x200a, 1);
            }
        }

        void Connect(PairTest server)
        {
            if (sle)
            {
                var param = new byte[27];
                server.address.CopyTo(param, 3);
                new byte[] {1, 1, 32, 0, 32, 0, 100, 0, 100, 0, 0, 0, 252, 1}.CopyTo(param, 9);
                radio.Dli(0x1401, param, true);
            }
            else
            {
                var param = new byte[25];
                new byte[] {96, 0, 48, 0, 0, 1}.CopyTo(param, 0);
                server.address.CopyTo(param, 6);
                new byte[] {1, 24, 0, 40, 0, 0, 0, 200, 0}.CopyTo(param, 12);
                radio.Hci(0x200d, param);
            }
        }

        void Connected(PairTest peer, bool server)
        {
            byte[] packet;
            if (sle)
            {
                packet = radio.ReadDli(p => p.Length >= 16 && p[0] == 0xa2 &&
                    BitConverter.ToUInt16(p, 1) == 0x1401 && p[5] == 0 && EqualAt(p, 10, peer.address), 12000);
                handle = BitConverter.ToUInt16(packet, 6);
            }
            else
            {
                packet = radio.ReadHci(p => p.Length >= 15 && p[0] == 4 && p[1] == 0x3e && p[3] == 1 &&
                    p[4] == 0 && p[7] == (server ? 1 : 0) && EqualAt(p, 9, peer.address), 12000);
                handle = BitConverter.ToUInt16(packet, 5);
            }
            if (handle > 4095) throw new InvalidDataException("Unexpected link handle");
        }

        void SendPdu(byte[] pdu)
        {
            byte channel = sle ? (byte)10 : (byte)4;
            byte[] header = {sle ? (byte)0xa3 : (byte)2, (byte)handle, (byte)(handle >> 8),
                             (byte)(pdu.Length + 4), 0, channel, 0, (byte)pdu.Length, 0};
            var frame = header.Concat(pdu).ToArray();
            if (sle) radio.WriteDli(frame);
            else radio.WriteHci(frame);
        }

        void Transfer(PairTest receiver, params byte[] pdu)
        {
            SendPdu(pdu);
            byte kind = sle ? (byte)0xa3 : (byte)2;
            byte channel = sle ? (byte)10 : (byte)4;
            Predicate<byte[]> match = p => p.Length >= 10 && p[0] == kind &&
                (BitConverter.ToUInt16(p, 1) & 4095) == receiver.handle && BitConverter.ToUInt16(p, 5) == channel;
            byte[] actual = sle ? receiver.radio.ReadDli(match, 5000) : receiver.radio.ReadHci(match, 5000);
            if (BitConverter.ToUInt16(actual, 3) != pdu.Length + 4 ||
                BitConverter.ToUInt16(actual, 7) != pdu.Length || !actual.Skip(9).SequenceEqual(pdu))
                throw new InvalidDataException("Data mismatch for opcode " + pdu[0].ToString("X2"));
        }

        void Discover(PairTest server)
        {
            if (sle)
            {
                Transfer(server, 2, 3, 64, 0, 1, 0);
                server.Transfer(this, 3, 3, 64, 0, 1, 0);
            }
            else
            {
                Transfer(server, 0x10, 1, 0, 255, 255, 0, 0x28);
                server.Transfer(this, new byte[] {0x11, 20, 1, 0, 3, 0}.Concat(RandomBytes(16)).ToArray());
                Transfer(server, 8, 1, 0, 3, 0, 3, 0x28);
                server.Transfer(this, new byte[] {9, 21, 2, 0, 10, 3, 0}.Concat(RandomBytes(16)).ToArray());
            }
        }

        void Exchange(PairTest server)
        {
            if (sle)
            {
                Transfer(server, new byte[] {0x0d, 3, 2, 0, 0}.Concat(RandomBytes(16)).ToArray());
                server.Transfer(this, 0x0e, 3);
                Transfer(server, 8, 3, 2, 0, 0);
                server.Transfer(this, new byte[] {9, 3}.Concat(RandomBytes(16)).ToArray());
            }
            else
            {
                Transfer(server, new byte[] {0x12, 3, 0}.Concat(RandomBytes(18)).ToArray());
                server.Transfer(this, 0x13);
                Transfer(server, 0x0a, 3, 0);
                server.Transfer(this, new byte[] {0x0b}.Concat(RandomBytes(18)).ToArray());
            }
        }

        static void Close(Dongle dongle, bool sle)
        {
            try
            {
                if (sle) dongle.Dli(0x0408, new byte[0]);
                else dongle.Hci(0x0c03);
            }
            finally { dongle.Radio(sle, false); }
        }

        static void WithLink(Dongle a, Dongle b, bool sle, Action<PairTest, PairTest> test,
                             bool bleActive = false)
        {
            string protocol = sle ? "SLE SSAP" : "BLE GATT";
            a.Radio(sle, true);
            try
            {
                b.Radio(sle, true);
                try
                {
                    var server = new PairTest(a, sle);
                    var client = new PairTest(b, sle);
                    if (client.address.SequenceEqual(server.address)) throw new IOException("Duplicate radio address");
                    server.Advertise(bleActive);
                    client.Connect(server);
                    try
                    {
                        client.Connected(server, false);
                        server.Connected(client, true);
                    }
                    catch (TimeoutException e)
                    {
                        string side = client.handle < 0 ? "client" : "server";
                        throw new TimeoutException(protocol + " " + side + " connection timed out", e);
                    }
                    Console.WriteLine(protocol + " connected");
                    client.Discover(server);
                    test(client, server);
                    if (sle) b.Dli(0x1403, new byte[] {(byte)client.handle, (byte)(client.handle >> 8), 0x10}, true);
                    else b.Hci(0x0406, (byte)client.handle, (byte)(client.handle >> 8), 0x13);
                }
                finally { Close(b, sle); }
            }
            finally { Close(a, sle); }
        }

        public static void Run(Dongle a, Dongle b, bool sle)
        {
            WithLink(a, b, sle, (client, server) => client.Exchange(server));
            Console.WriteLine(sle ? "SLE SSAP PASS, verified 16 bytes each way" :
                                    "BLE GATT PASS, verified 18 bytes each way");
        }

        public static void Coexist(Dongle a, Dongle b, bool bleFirst, int stressSeconds, int window)
        {
            bool clean = true;
            Console.WriteLine(bleFirst ? "BLE first" : "SLE first");
            WithLink(a, b, !bleFirst, (firstClient, firstServer) =>
            {
                firstClient.Exchange(firstServer);
                WithLink(a, b, bleFirst, (secondClient, secondServer) =>
                {
                    if (stressSeconds > 0)
                    {
                        clean = Stress(firstClient, firstServer, secondClient, secondServer, stressSeconds, window);
                        return;
                    }
                    for (int i = 0; i < 3; i++)
                    {
                        secondClient.Exchange(secondServer);
                        firstClient.Exchange(firstServer);
                        Console.WriteLine("Both links active, round {0} verified", i + 1);
                    }
                }, bleActive: bleFirst);
                firstClient.Exchange(firstServer);
            });
            Console.WriteLine("Original link verified before, during and after second link");
            if (!clean) throw new IOException("Stream delivery errors (see FINAL counts)");
            Console.WriteLine("COEX PASS");
        }
    }
}
