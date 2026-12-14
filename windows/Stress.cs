// SPDX-License-Identifier: GPL-2.0-only
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Threading;
using System.Threading.Tasks;

namespace WS73E
{
    internal sealed partial class PairTest
    {
        const int ValueSize = 16;

        // Each flow has one writer and one reader, on opposite USB devices.
        sealed class Flow
        {
            readonly PairTest source, target;
            readonly byte[] header;
            readonly int window;
            public readonly AclFlow Credits;
            readonly byte[] marker = RandomBytes(ValueSize - 4);
            readonly HashSet<int> missing = new HashSet<int>();
            public readonly string Name;
            public volatile int Sent, Good, Bad, Duplicate, Late;
            int highest;
            public volatile int MaxGap;
            int lastReceive, lastSend;

            public Flow(PairTest tx, PairTest rx, bool client, int windowSize)
            {
                Credits = tx.radio.GetAclFlow(tx.sle);
                window = Math.Min(windowSize, Credits.Capacity);
                source = tx;
                target = rx;
                Name = (tx.sle ? "SLE" : "BLE") + (client ? "_C2S" : "_S2C");
                // SSAP Write Command / Value Notification, ATT Write Command / Handle Value Notification.
                if (tx.sle)
                    header = client ? new byte[] {12, 3, 2, 0, 0} : new byte[] {15, 3, 2, 0, ValueSize, 0};
                else
                    header = client ? new byte[] {0x52, 3, 0} : new byte[] {0x1b, 3, 0};
            }

            byte[] Payload(int seq)
            {
                var pdu = new byte[header.Length + ValueSize];
                header.CopyTo(pdu, 0);
                BitConverter.GetBytes(seq).CopyTo(pdu, header.Length);
                marker.CopyTo(pdu, header.Length + 4);
                return pdu;
            }

            public void Fill(int now)
            {
                // Only the local controller's completion events release credits.
                // Do not wait here: the other protocol may still have space.
                if (now - lastSend > 5000 && Credits.InFlight >= window)
                    throw new TimeoutException(Name + " controller stopped returning credits");
                while (Credits.InFlight < window)
                {
                    source.SendPdu(Payload(Sent + 1));
                    Sent++;
                    lastSend = now;
                }
            }

            public void Receive(byte[] p, int now)
            {
                if (p.Length < 1) { Bad++; return; }
                if (source.sle && p[0] == 0xa2)
                {
                    if (p.Length >= 5 && BitConverter.ToUInt16(p, 1) == 0x1403)
                        throw new IOException(Name + " link released");
                    return;
                }
                if (!source.sle && p[0] == 4)
                {
                    if (p.Length >= 7 && p[1] == 5)
                        throw new IOException(Name + " disconnected, reason " + p[6]);
                    return;
                }
                if (p.Length != 9 + header.Length + ValueSize || p[0] != (source.sle ? 0xa3 : 2) ||
                    (BitConverter.ToUInt16(p, 1) & 4095) != target.handle ||
                    BitConverter.ToUInt16(p, 3) != p.Length - 5 ||
                    BitConverter.ToUInt16(p, 5) != (source.sle ? 10 : 4) ||
                    BitConverter.ToUInt16(p, 7) != p.Length - 9)
                {
                    Bad++;
                    return;
                }
                int seq = BitConverter.ToInt32(p, 9 + header.Length);
                if (seq < 1 || seq > Sent + 1 || !EqualAt(p, 9, Payload(seq))) { Bad++; return; }
                if (seq <= highest)
                {
                    if (!missing.Remove(seq)) { Duplicate++; return; }
                    Late++;
                }
                else
                {
                    for (int gap = highest + 1; gap < seq; gap++) missing.Add(gap);
                    highest = seq;
                }
                Good++;
                MaxGap = Math.Max(MaxGap, now - lastReceive);
                lastReceive = now;
            }
        }

        static void Stream(Dongle device, Flow[] outgoing, Flow[] incoming, Stopwatch clock,
                           int duration, CancellationTokenSource stop)
        {
            device.SetReadTimeout(10);
            Action<bool, byte[]> receive = (sle, data) =>
                incoming[sle ? 0 : 1].Receive(data, (int)clock.ElapsedMilliseconds);
            try
            {
                while (!stop.IsCancellationRequested)
                {
                    int now = (int)clock.ElapsedMilliseconds;
                    if (now < duration)
                    {
                        foreach (var flow in outgoing) flow.Fill(now);
                    }
                    else if (now >= duration + 3000) break;
                    device.Pump(receive);
                }
            }
            catch { stop.Cancel(); throw; }
            finally { device.SetReadTimeout(1200); }
        }

        static void Report(string stage, long ms, Flow[] flows)
        {
            foreach (var flow in flows)
                Console.WriteLine(String.Format(CultureInfo.InvariantCulture,
                    "{0},{1},{2},{3},{4},{5},{6},{7},{8}", stage, ms, flow.Name, flow.Sent,
                    flow.Good, flow.Bad, flow.Duplicate, flow.Late, flow.MaxGap));
        }

        static bool Stress(PairTest c1, PairTest s1, PairTest c2, PairTest s2, int seconds, int window)
        {
            PairTest sleClient = c1.sle ? c1 : c2, sleServer = s1.sle ? s1 : s2;
            PairTest bleClient = c1.sle ? c2 : c1, bleServer = s1.sle ? s2 : s1;
            var up = new[] { new Flow(sleClient, sleServer, true, window),
                             new Flow(bleClient, bleServer, true, window) };
            var down = new[] { new Flow(sleServer, sleClient, false, window),
                               new Flow(bleServer, bleClient, false, window) };
            var flows = new[] { up[0], down[0], up[1], down[1] };
            Console.WriteLine("START {0:o} seconds={1} window={2} value={3}", DateTimeOffset.Now, seconds, window, ValueSize);
            Console.WriteLine("stage,ms,stream,sent,unique,bad,duplicate,reordered,max_gap_ms");
            using (var stop = new CancellationTokenSource())
            {
                int duration = seconds * 1000;
                var clock = Stopwatch.StartNew();
                var workers = new[] {
                    Task.Run(() => Stream(c1.radio, up, down, clock, duration, stop)),
                    Task.Run(() => Stream(s1.radio, down, up, clock, duration, stop))
                };
                try
                {
                    while (!Task.WaitAll(workers, Math.Min(30000, duration)))
                        Report("SAMPLE", clock.ElapsedMilliseconds, flows);
                }
                catch (AggregateException error)
                {
                    throw error.Flatten().InnerExceptions[0];
                }
                finally { Report("FINAL", clock.ElapsedMilliseconds, flows); }
                bool clean = true;
                foreach (var device in new[] { c1.radio, s1.radio })
                {
                    Console.WriteLine("USB {0} reads={1} invalid={2} peak_pending={3}",
                        device == c1.radio ? "client" : "server", device.UsbPackets, device.InvalidPackets, device.PeakPending);
                    if (device.InvalidPackets != 0) clean = false;
                }
                foreach (var flow in flows)
                {
                    var credits = flow.Credits;
                    Console.WriteLine("ACL {0} capacity={1} peak={2} submitted={3} completed={4} pending={5} overflow={6} unexpected={7}",
                        flow.Name, credits.Capacity, credits.Peak, credits.Submitted, credits.Completed,
                        credits.InFlight, credits.Overflows, credits.UnexpectedCompletions);
                    if (credits.Submitted != credits.Completed || credits.InFlight != 0 ||
                        credits.Overflows != 0 || credits.UnexpectedCompletions != 0)
                        clean = false;
                    int lost = flow.Sent - flow.Good;
                    Console.WriteLine(String.Format(CultureInfo.InvariantCulture,
                        "RESULT {0} delivered={1} lost={2} loss_pct={3:F6} kbit_s={4:F3}",
                        flow.Name, flow.Good, lost, 100.0 * lost / Math.Max(1, flow.Sent),
                        8.0 * ValueSize * flow.Good / duration));
                    if (flow.Good == 0 || lost != 0 || flow.Bad != 0 || flow.Duplicate != 0) clean = false;
                }
                return clean;
            }
        }
    }
}
