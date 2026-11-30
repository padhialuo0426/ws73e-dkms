#!/usr/bin/env python3
"""Exercise GATT/ATT over real WS73E LE links using HCI user channels."""

import argparse
from collections import deque
from contextlib import ExitStack, suppress
import importlib.util
import itertools
from pathlib import Path
import secrets
import socket
import struct
import time
import uuid


spec = importlib.util.spec_from_file_location("radio", Path(__file__).with_name("test-native-radio.py"))
radio = importlib.util.module_from_spec(spec)
spec.loader.exec_module(radio)

ATT_CID = 4
ATT_ENTRY = 3


class Hci:
    def __init__(self, index, management, trace=False):
        self.index = index
        self.management = management
        self.trace = trace
        self.queue = deque(maxlen=128)
        self.handle = None

    def __enter__(self):
        info = self.management.command(self.index, 0x0004)
        self.address = info[:6]
        self.was_powered = bool(struct.unpack_from("<I", info, 13)[0] & 1)
        if self.was_powered:
            self.management.command(self.index, 0x0005, b"\x00")
        self.sock = socket.socket(socket.AF_BLUETOOTH, socket.SOCK_RAW, socket.BTPROTO_HCI)
        try:
            radio.bind_hci(self.sock, self.index, 1)  # HCI_CHANNEL_USER
        except BaseException:
            self.sock.close()
            if self.was_powered:
                self.management.command(self.index, 0x0005, b"\x01")
            raise
        return self

    def __exit__(self, *_):
        self.sock.close()
        if self.was_powered:
            self.management.command(self.index, 0x0005, b"\x01")

    def send(self, packet):
        if self.trace:
            print(f"hci{self.index} SEND {packet.hex()}", flush=True)
        self.sock.sendall(packet)

    def receive(self, matches, what, seconds=6):
        for i, prior in enumerate(self.queue):
            if matches(prior):
                del self.queue[i]
                return prior
        deadline = time.monotonic() + seconds
        while (remaining := deadline - time.monotonic()) > 0:
            self.sock.settimeout(remaining)
            try:
                packet = self.sock.recv(4096)
            except TimeoutError:
                break
            if self.trace:
                print(f"hci{self.index} RECV {packet.hex()}", flush=True)
            if matches(packet):
                return packet
            self.queue.append(packet)
        raise TimeoutError(f"hci{self.index}: {what}")

    def command(self, opcode, data=b""):
        self.send(struct.pack("<BHB", 1, opcode, len(data)) + data)

        def completion(packet):
            if packet[:2] == b"\x04\x0e" and len(packet) >= 7:
                return struct.unpack_from("<H", packet, 4)[0] == opcode
            if packet[:2] == b"\x04\x0f" and len(packet) >= 7:
                return struct.unpack_from("<H", packet, 5)[0] == opcode
            return False

        reply = self.receive(completion, f"no HCI response to {opcode:#06x}")
        status = reply[6] if reply[1] == 0x0e else reply[3]
        if status:
            raise RuntimeError(f"hci{self.index}: HCI {opcode:#06x} status {status:#04x}")
        return reply[7:]

    def prepare(self):
        self.command(0x0c03)  # Reset
        if self.command(0x1009) != self.address:
            self.command(0xfc32, self.address)  # SDK vendor command for the factory address
        self.command(0x0c01, struct.pack("<Q", (1 << 61) | (1 << 4)))  # LE Meta and disconnect
        self.command(0x2001, struct.pack("<Q", 1))  # LE Connection Complete

    def advertise(self):
        self.command(0x2006, struct.pack("<HHBBB6sBB", 0x30, 0x40, 0, 0, 0, bytes(6), 7, 0))
        data = b"\x02\x01\x06"
        self.command(0x2008, bytes((len(data),)) + data.ljust(31, b"\0"))
        self.command(0x200a, b"\x01")

    def connect(self, peer):
        self.command(0x200d, struct.pack("<HHBB6sBHHHHHH", 0x60, 0x30, 0, 0, peer.address, 0,
                                         0x18, 0x28, 0, 200, 0, 0))

    def connection(self, peer, role):
        packet = self.receive(lambda p: p[:2] == b"\x04\x3e" and len(p) >= 15 and p[3] in (1, 0x0a),
                              "LE Connection Complete timeout")
        if packet[4] or packet[7] != role or packet[9:15] != peer.address:
            raise RuntimeError(f"hci{self.index}: unexpected LE connection {packet.hex()}")
        self.handle = struct.unpack_from("<H", packet, 5)[0]
        print(f"GATT_HCI_CONNECTED hci{self.index} peer=hci{peer.index} handle={self.handle}", flush=True)

    def att_send(self, pdu):
        l2cap = struct.pack("<HH", len(pdu), ATT_CID) + pdu
        self.send(struct.pack("<BHH", 2, self.handle, len(l2cap)) + l2cap)

    def att_receive(self, opcode):
        def match(packet):
            if len(packet) < 10 or packet[0] != 2:
                return False
            handle, acl_length, length, channel = struct.unpack_from("<4H", packet, 1)
            return (handle & 0xfff == self.handle and channel == ATT_CID and len(packet) == 5 + acl_length
                    and len(packet) == 9 + length and packet[9] in (opcode, 1))

        pdu = self.receive(match, f"ATT {opcode:#04x} timeout")[9:]
        if pdu[0] == 1:
            raise RuntimeError(f"hci{self.index}: ATT error {pdu.hex()}")
        return pdu


def gatt_application(server, client):
    service, characteristic = uuid.uuid4().bytes[::-1], uuid.uuid4().bytes[::-1]
    uplink, downlink = secrets.token_bytes(18), secrets.token_bytes(18)

    client.att_send(struct.pack("<BHHH", 0x10, 1, 0xffff, 0x2800))  # Read by group type
    if server.att_receive(0x10) != struct.pack("<BHHH", 0x10, 1, 0xffff, 0x2800):
        raise RuntimeError("ATT primary-service discovery request mismatch")
    server.att_send(struct.pack("<BBHH", 0x11, 20, 1, ATT_ENTRY) + service)
    if client.att_receive(0x11) != struct.pack("<BBHH", 0x11, 20, 1, ATT_ENTRY) + service:
        raise RuntimeError("ATT service discovery data mismatch")

    client.att_send(struct.pack("<BHHH", 0x08, 1, ATT_ENTRY, 0x2803))  # Read by type
    if server.att_receive(0x08) != struct.pack("<BHHH", 0x08, 1, ATT_ENTRY, 0x2803):
        raise RuntimeError("ATT characteristic discovery request mismatch")
    declaration = struct.pack("<BBHBH", 0x09, 21, 2, 0x0a, ATT_ENTRY) + characteristic
    server.att_send(declaration)
    if client.att_receive(0x09) != declaration:
        raise RuntimeError("ATT characteristic declaration mismatch")

    client.att_send(struct.pack("<BH", 0x12, ATT_ENTRY) + uplink)
    if server.att_receive(0x12) != struct.pack("<BH", 0x12, ATT_ENTRY) + uplink:
        raise RuntimeError("GATT Write Request data mismatch")
    server.att_send(b"\x13")
    if client.att_receive(0x13) != b"\x13":
        raise RuntimeError("GATT Write Response mismatch")

    client.att_send(struct.pack("<BH", 0x0a, ATT_ENTRY))
    if server.att_receive(0x0a) != struct.pack("<BH", 0x0a, ATT_ENTRY):
        raise RuntimeError("GATT Read Request mismatch")
    server.att_send(b"\x0b" + downlink)
    if client.att_receive(0x0b) != b"\x0b" + downlink:
        raise RuntimeError("GATT Read Response data mismatch")
    print(f"GATT_HCI_PASS hci{client.index}->hci{server.index} write={uplink.hex()} "
          f"hci{server.index}->hci{client.index} read={downlink.hex()}", flush=True)


def pair(management, server_index, client_index, trace):
    with ExitStack() as stack:
        server = stack.enter_context(Hci(server_index, management, trace))
        client = stack.enter_context(Hci(client_index, management, trace))
        for controller in (server, client):
            controller.prepare()
        server.advertise()
        try:
            client.connect(server)
            client.connection(server, 0)
            server.connection(client, 1)
            gatt_application(server, client)
        finally:
            if client.handle is None:
                with suppress(RuntimeError, OSError):
                    client.command(0x200e)  # LE Create Connection Cancel
            else:
                with suppress(RuntimeError, OSError):
                    client.command(0x0406, struct.pack("<HB", client.handle, 0x13))
                    for controller in (server, client):
                        controller.receive(lambda p: p[:2] == b"\x04\x05", "disconnect event", 2)
            with suppress(RuntimeError, OSError):
                server.command(0x200a, b"\x00")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("indices", nargs="+", type=int)
    parser.add_argument("--trace", action="store_true")
    args = parser.parse_args()
    if len(args.indices) < 2 or len(args.indices) != len(set(args.indices)):
        parser.error("pass at least two different HCI indices")
    failures = 0
    with radio.Mgmt() as management:
        for server, client in itertools.combinations(args.indices, 2):
            try:
                pair(management, server, client, args.trace)
            except (OSError, RuntimeError) as exc:
                failures += 1
                print(f"GATT_HCI_FAIL hci{server} hci{client} {exc}", flush=True)
    return int(bool(failures))


if __name__ == "__main__":
    raise SystemExit(main())
