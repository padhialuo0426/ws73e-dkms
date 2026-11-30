#!/usr/bin/env python3
"""Native WS73E SLE link and SSAP application-data round trips."""

import argparse
from collections import deque
from contextlib import ExitStack, suppress
import itertools
import os
import secrets
import select
import struct
import time


DLI_COMMAND = 0xa1
DLI_EVENT = 0xa2
DLI_ACL = 0xa3
CMD_STATUS = 1
CMD_COMPLETE = 2
READ_ADDRESS = 0x0406
ANNOUNCE_PARAMS = 0x0c02
ANNOUNCE_DATA = 0x0c03
ANNOUNCE_ENABLE = 0x0c05
LINK_ESTABLISH = 0x1401
LINK_CANCEL = 0x1402
LINK_RELEASE = 0x1403
SSAP_TCID = 0x0a
PROPERTY_HANDLE = 2


class Peer:
    def __init__(self, path, trace=False):
        self.path = path
        self.trace = trace
        self.pending = bytearray()
        self.frames = deque(maxlen=128)
        self.handle = None

    def __enter__(self):
        self.fd = os.open(self.path, os.O_RDWR | os.O_CLOEXEC)
        return self

    def __exit__(self, *_):
        os.close(self.fd)

    def send(self, kind, code, data=b""):
        frame = struct.pack("<BHH", kind, code, len(data)) + data
        if self.trace:
            print(f"{self.path} SEND {frame.hex()}", flush=True)
        if os.write(self.fd, frame) != len(frame):
            raise OSError(f"{self.path}: short DLI write")

    def receive(self, matches, what, seconds=8):
        deadline = time.monotonic() + seconds
        for index, frame in enumerate(self.frames):
            if matches(*frame):
                del self.frames[index]
                return frame
        while (remaining := deadline - time.monotonic()) > 0:
            if len(self.pending) >= 5:
                kind, code, length = struct.unpack_from("<BHH", self.pending)
                if kind not in (0xa2, 0xa3, 0xa4, 0xa5) or length > 4096:
                    raise RuntimeError(f"{self.path}: malformed DLI frame {self.pending[:32].hex()}")
                if len(self.pending) >= 5 + length:
                    data = bytes(self.pending[5:5 + length])
                    del self.pending[:5 + length]
                    if self.trace:
                        print(f"{self.path} RECV {kind:02x}/{code:04x} {data.hex()}", flush=True)
                    if matches(kind, code, data):
                        return kind, code, data
                    self.frames.append((kind, code, data))
                    continue
            if not select.select([self.fd], [], [], remaining)[0]:
                break
            raw = os.read(self.fd, 4096)
            if not raw:
                raise OSError(f"{self.path}: SLE device closed")
            self.pending.extend(raw)
        last = "; ".join(f"{kind:02x}/{code:04x}:{data[:28].hex()}" for kind, code, data in list(self.frames)[-8:])
        raise TimeoutError(f"{self.path}: no {what}; recent frames {last}")

    def command(self, opcode, data=b"", asynchronous=False):
        self.send(DLI_COMMAND, opcode, data)

        def response(kind, code, body):
            if kind != DLI_EVENT or code not in (CMD_STATUS, CMD_COMPLETE) or len(body) < 4:
                return False
            if struct.unpack_from("<H", body)[0] != opcode:
                return False
            if body[3]:
                raise RuntimeError(f"{self.path}: DLI {opcode:#06x} status {body[3]:#04x}")
            return asynchronous or code == CMD_COMPLETE

        return self.receive(response, f"DLI {opcode:#06x} response", 4)[2][4:]

    def address(self):
        address = self.command(READ_ADDRESS)
        if len(address) != 6:
            raise RuntimeError(f"{self.path}: invalid SLE address {address.hex()}")
        return address

    def announce(self, address):
        params = bytearray(49)
        params[:3] = bytes((1, 3, 0))  # Handle, connectable/scannable, negotiable T role.
        params[3:9] = (200).to_bytes(3, "little") * 2
        params[9] = 7  # All three announce channels.
        params[12:18] = address
        params[25] = 0x7f
        params[34] = 1
        struct.pack_into("<HHHH", params, 37, 100, 100, 0, 500)
        self.command(ANNOUNCE_PARAMS, params)
        name = b"WS73E-SSAP"
        data = bytes((len(name) + 1, 9)) + name
        self.command(ANNOUNCE_DATA, bytes((1, 3, len(data))) + data)
        self.command(ANNOUNCE_ENABLE, bytes((1, 1, 0, 0, 0)))

    def connect(self, remote):
        # USB E host SDK defaults, gle_hci_connect_param_init, with the peer address.
        params = bytearray(27)
        params[3:9] = remote
        params[9:11] = b"\x01\x01"
        struct.pack_into("<HH6H", params, 11, 32, 32, 100, 100, 0, 508, 0, 0)
        self.command(LINK_ESTABLISH, params, asynchronous=True)

    def connection(self, remote):
        # Connection-complete DLI status, handle, role, address type, peer address.
        def connected(kind, event, body):
            return (kind == DLI_EVENT and event == LINK_ESTABLISH
                    and len(body) >= 11 and body[0] == 0 and body[5:11] == remote)

        _, event, data = self.receive(connected, "link establishment event for peer", 12)
        self.handle = struct.unpack_from("<H", data, 1)[0]
        if self.handle > 0xfff:
            raise RuntimeError(f"{self.path}: invalid link handle {self.handle:#x}")
        print(f"SLE_CONNECTED {self.path} remote={remote.hex(':')} event={event:#06x} handle={self.handle}",
              flush=True)

    def ssap_send(self, pdu):
        dtap = struct.pack("<BBH", SSAP_TCID, 0, len(pdu)) + pdu
        self.send(DLI_ACL, self.handle, dtap)

    def ssap_receive(self, opcode):
        def is_ssap(kind, code, data):
            return (kind == DLI_ACL and code & 0xfff == self.handle and len(data) >= 6
                    and data[:2] == bytes((SSAP_TCID, 0))
                    and struct.unpack_from("<H", data, 2)[0] == len(data) - 4
                    and data[4] in (opcode, 1))

        pdu = self.receive(is_ssap, f"SSAP opcode {opcode:#04x}")[2][4:]
        if pdu[0] == 1:
            raise RuntimeError(f"{self.path}: SSAP error response {pdu.hex()}")
        return pdu

    def disconnect(self):
        if self.handle is not None:
            self.command(LINK_RELEASE, struct.pack("<HB", self.handle, 0x10), asynchronous=True)
            self.handle = None


def ssap_exchange(server, client):
    uplink, downlink = secrets.token_bytes(16), secrets.token_bytes(16)
    item = struct.pack("<HB", PROPERTY_HANDLE, 0)
    client.ssap_send(struct.pack("<BBHH", 0x02, 0x03, 64, 1))  # Exchange Info Request
    request = server.ssap_receive(0x02)
    if request != struct.pack("<BBHH", 0x02, 0x03, 64, 1):
        raise RuntimeError(f"wrong SSAP exchange information {request.hex()}")
    server.ssap_send(bytes((0x03,)) + request[1:])
    if client.ssap_receive(0x03) != bytes((0x03,)) + request[1:]:
        raise RuntimeError("invalid SSAP Exchange Info Response")

    client.ssap_send(b"\x0d\x03" + item + uplink)  # Write Request
    received_uplink = server.ssap_receive(0x0d)
    if received_uplink != b"\x0d\x03" + item + uplink:
        raise RuntimeError(f"wrong SSAP write request {received_uplink.hex()}")
    server.ssap_send(b"\x0e\x03")  # Write Response, complete and successful
    if client.ssap_receive(0x0e) != b"\x0e\x03":
        raise RuntimeError("SSAP write was not acknowledged")

    client.ssap_send(b"\x08\x03" + item)  # Read Request
    if server.ssap_receive(0x08) != b"\x08\x03" + item:
        raise RuntimeError("wrong SSAP read request")
    server.ssap_send(b"\x09\x03" + downlink)  # Read Response
    if client.ssap_receive(0x09) != b"\x09\x03" + downlink:
        raise RuntimeError("SSAP read response data mismatch")
    print(f"SSAP_PASS {client.path}->{server.path} write={uplink.hex()} "
          f"{server.path}->{client.path} read={downlink.hex()}", flush=True)


def ssap_pair(first, second, trace):
    with ExitStack() as stack:
        server = stack.enter_context(Peer(first, trace))
        client = stack.enter_context(Peer(second, trace))
        server_address, client_address = server.address(), client.address()
        if server_address == client_address:
            raise RuntimeError("controllers report the same SLE address")
        server.announce(server_address)
        try:
            client.connect(server_address)
            client.connection(server_address)
            server.connection(client_address)
            ssap_exchange(server, client)
        finally:
            if client.handle is not None:
                with suppress(OSError, RuntimeError):
                    client.disconnect()
            else:
                with suppress(OSError, RuntimeError):
                    client.command(LINK_CANCEL, asynchronous=True)
            with suppress(OSError, RuntimeError):
                server.command(ANNOUNCE_ENABLE, bytes((0, 1, 0, 0, 0)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("devices", nargs="+")
    parser.add_argument("--trace", action="store_true")
    args = parser.parse_args()
    if len(args.devices) < 2 or len(set(args.devices)) != len(args.devices):
        parser.error("pass two or more distinct SLE device nodes")
    failures = 0
    for a, b in itertools.combinations(args.devices, 2):
        try:
            ssap_pair(a, b, args.trace)
        except (OSError, RuntimeError) as exc:
            print(f"SSAP_FAIL {a} {b} {exc}", flush=True)
            failures += 1
    return int(bool(failures))


if __name__ == "__main__":
    raise SystemExit(main())
