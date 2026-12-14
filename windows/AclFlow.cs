// SPDX-License-Identifier: GPL-2.0-only
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;

namespace WS73E
{
    // Controller credits are local to one radio on one physical dongle.
    // A completed USB transfer or a peer's receipt does not release a credit.
    public sealed class AclFlow
    {
        readonly Dictionary<int, int> byHandle = new Dictionary<int, int>();
        public int Capacity { get; private set; }
        public int MaxPayload { get; private set; }
        public int InFlight { get; private set; }
        public int Peak { get; private set; }
        public long Submitted { get; private set; }
        public long Completed { get; private set; }
        public int Overflows { get; private set; }
        public int UnexpectedCompletions { get; private set; }

        internal AclFlow(byte[] bufferSize)
        {
            if (bufferSize.Length < 3 || bufferSize[2] == 0 || BitConverter.ToUInt16(bufferSize, 0) == 0)
                throw new InvalidDataException("Invalid ACL buffer size");
            MaxPayload = BitConverter.ToUInt16(bufferSize, 0);
            Capacity = bufferSize[2];
        }

        internal void SubmittedPacket(int handle)
        {
            int used;
            byHandle.TryGetValue(handle, out used);
            byHandle[handle] = used + 1;
            Submitted++;
            InFlight++;
            Peak = Math.Max(Peak, InFlight);
        }

        void Complete(int handle, int count)
        {
            int used;
            byHandle.TryGetValue(handle, out used);
            if (count > used)
            {
                UnexpectedCompletions += count - used;
                count = used;
            }
            if (used == count) byHandle.Remove(handle);
            else byHandle[handle] = used - count;
            Completed += count;
            InFlight -= count;
        }

        // A disconnected handle has no outstanding traffic after the controller
        // flush. Keep flushed packets separate from confirmed completions.
        void Flush(int handle)
        {
            int used;
            if (!byHandle.TryGetValue(handle, out used)) return;
            byHandle.Remove(handle);
            InFlight -= used;
        }

        internal void Reset()
        {
            byHandle.Clear();
            InFlight = 0;
        }

        internal void DliEvent(byte[] packet)
        {
            if (packet.Length < 5 || packet[0] != 0xa2) return;
            int code = BitConverter.ToUInt16(packet, 1);
            if (code == 0x000b) Overflows++;
            if (code == 0x1403 && packet.Length >= 9 && packet[5] == 0)
                Flush(BitConverter.ToUInt16(packet, 6));
            if (code == 2 && packet.Length >= 9 && BitConverter.ToUInt16(packet, 5) == 0x0408 && packet[8] == 0)
                Reset();
            if (code != 9) return;
            // WS73 DLI: one LE16 link handle and a one-byte count.
            if (packet.Length != 8 || BitConverter.ToUInt16(packet, 3) != 3)
                throw new InvalidDataException("Invalid SLE completion");
            Complete(BitConverter.ToUInt16(packet, 5), packet[7]);
        }

        internal void HciEvent(byte[] packet)
        {
            if (packet.Length < 3 || packet[0] != 4) return;
            if (packet[1] == 0x1a) Overflows++;
            if (packet[1] == 5 && packet.Length == 7 && packet[3] == 0)
                Flush(BitConverter.ToUInt16(packet, 4));
            if (packet[1] == 0x0e && packet.Length >= 7 && BitConverter.ToUInt16(packet, 4) == 0x0c03 && packet[6] == 0)
                Reset();
            if (packet[1] != 0x13) return;
            if (packet.Length < 4 || packet[2] != packet.Length - 3 || packet.Length != 4 + packet[3] * 4)
                throw new InvalidDataException("Invalid BLE completion");
            for (int offset = 4; offset < packet.Length; offset += 4)
                Complete(BitConverter.ToUInt16(packet, offset), BitConverter.ToUInt16(packet, offset + 2));
        }
    }

    public sealed partial class Dongle
    {
        AclFlow sleFlow, bleFlow;

        public AclFlow GetAclFlow(bool sle)
        {
            if (sle)
            {
                if (sleFlow == null) sleFlow = new AclFlow(Dli(0x0402, new byte[0]));
                return sleFlow;
            }
            if (bleFlow == null) bleFlow = new AclFlow(Hci(0x2002));
            return bleFlow;
        }

        void WriteRadio(bool sle, byte[] data)
        {
            byte channel = sle ? Sle : Ble;
            byte type = sle ? (byte)0xa0 : (byte)0;
            if (data.Length == 0 || data[0] != (sle ? 0xa3 : 2))
            {
                Send(channel, type, data);
                return;
            }
            if (data.Length < 5 || Word(data, 3) != data.Length - 5)
                throw new InvalidDataException("ACL length mismatch");
            var flow = GetAclFlow(sle);
            if (data.Length - 5 > flow.MaxPayload) throw new ArgumentOutOfRangeException("data");
            // Synchronous API: keep receiving both channels while waiting for space.
            if (flow.InFlight >= flow.Capacity)
            {
                var timer = Stopwatch.StartNew();
                while (flow.InFlight >= flow.Capacity)
                {
                    if (timer.ElapsedMilliseconds >= 3000)
                        throw new TimeoutException(sle ? "SLE flow stalled" : "BLE flow stalled");
                    try { ReceivePacket(); }
                    catch (TimeoutException) { }
                }
            }
            Send(channel, type, data);
            flow.SubmittedPacket(Word(data, 1) & 0xfff);
        }
    }
}
