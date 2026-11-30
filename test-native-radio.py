#!/usr/bin/env python3
"""Exchange independent, random advertisements over BLE and SLE."""

import argparse
import ctypes
import os
import secrets
import select
import socket
import struct
import time
from contextlib import ExitStack


def token(protocol):
    return f"{protocol}-{secrets.token_hex(6)}".encode()


def local_name(name):
    return bytes((len(name) + 1, 0x09)) + name


def bind_hci(sock, index, channel):
    try:
        sock.bind((index, channel))
    except (OSError, TypeError) as exc:
        if "wrong format" not in str(exc) and not isinstance(exc, TypeError):
            raise
        # Older Python builds only expose the device index in HCI bind().
        address = struct.pack("=HHH", socket.AF_BLUETOOTH, index, channel)
        libc = ctypes.CDLL(None, use_errno=True)
        if libc.bind(sock.fileno(), ctypes.c_char_p(address), len(address)) < 0:
            error = ctypes.get_errno()
            raise OSError(error, os.strerror(error)) from exc


class Mgmt:
    def __enter__(self):
        self.sock = socket.socket(socket.AF_BLUETOOTH, socket.SOCK_RAW, socket.BTPROTO_HCI)
        bind_hci(self.sock, 0xffff, 3)  # HCI_DEV_NONE, HCI_CHANNEL_CONTROL
        return self

    def __exit__(self, *_):
        self.sock.close()

    def events(self, deadline):
        while (remaining := deadline - time.monotonic()) > 0:
            self.sock.settimeout(remaining)
            try:
                packet = self.sock.recv(4096)
            except TimeoutError:
                break
            if len(packet) >= 6:
                event, index, length = struct.unpack_from("<HHH", packet)
                if len(packet) == 6 + length:
                    yield event, index, packet[6:]

    def command(self, index, opcode, data=b""):
        self.sock.sendall(struct.pack("<HHH", opcode, index, len(data)) + data)
        for event, source, body in self.events(time.monotonic() + 5):
            if source == index and event in (1, 2) and len(body) >= 3:
                returned, status = struct.unpack_from("<HB", body)
                if returned == opcode:
                    if status:
                        raise RuntimeError(f"hci{index} MGMT {opcode:#06x}: status {status:#04x}")
                    return body[3:]
        raise TimeoutError(f"hci{index} MGMT {opcode:#06x}: response timeout")

    def ready(self, index):
        for _ in range(20):
            try:
                info = self.command(index, 0x0004)  # Read Controller Information
            except RuntimeError as exc:
                if "status 0x11" not in str(exc):
                    raise
                time.sleep(0.2)
                continue
            if not struct.unpack_from("<I", info, 13)[0] & 1:
                self.command(index, 0x0005, b"\x01")  # Set Powered
            return
        raise RuntimeError(f"hci{index} did not become ready")

    def exchange(self, transmitter, receiver):
        marker = token("BLE")
        features = self.command(transmitter, 0x003d)  # Read Advertising Features
        limit, used = features[6:8]
        instance = next(i for i in range(1, limit + 1) if i not in features[8:8 + used])
        data = local_name(marker)
        self.command(transmitter, 0x003e, struct.pack("<BIHHBB", instance, 2, 0, 30, len(data), 0) + data)
        try:
            self.command(receiver, 0x0023, b"\x06")  # Start LE discovery
            try:
                for event, source, body in self.events(time.monotonic() + 12):
                    if event == 0x0012 and source == receiver and len(body) >= 14:
                        length = struct.unpack_from("<H", body, 12)[0]
                        if local_name(marker) in body[14:14 + length]:
                            print(f"BLE hci{transmitter} -> hci{receiver}: {marker.decode()}", flush=True)
                            return
                raise TimeoutError(f"hci{receiver} did not hear {marker.decode()}")
            finally:
                self.command(receiver, 0x0024, b"\x06")  # Stop discovery
        finally:
            self.command(transmitter, 0x003f, bytes((instance,)))


class Sle:
    # Command framing and discovery payload layouts from the SDK 1.10.113
    # gle_hci_send_data and gle_aa_dev_discovery_ui routines.
    READ_ADDRESS = 0x0406
    ANNOUNCE_PARAMS = 0x0c02
    ANNOUNCE_DATA = 0x0c03
    ANNOUNCE_ENABLE = 0x0c05
    SEEK_PARAMS = 0x1001
    SEEK_ENABLE = 0x1002

    def __init__(self, path):
        self.path = path
        self.pending = bytearray()

    def __enter__(self):
        self.fd = os.open(self.path, os.O_RDWR | os.O_CLOEXEC)
        print(f"SLE controller enabled on {self.path}", flush=True)
        return self

    def __exit__(self, *_):
        os.close(self.fd)

    def events(self, deadline):
        while (remaining := deadline - time.monotonic()) > 0:
            if len(self.pending) >= 5:
                indicator, event, length = struct.unpack_from("<BHH", self.pending)
                if indicator != 0xa2 or length > 4096:
                    raise RuntimeError(f"{self.path}: unexpected DLI frame {self.pending[:32].hex()}")
                if len(self.pending) >= 5 + length:
                    data = bytes(self.pending[5:5 + length])
                    del self.pending[:5 + length]
                    yield event, data
                    continue
            if not select.select([self.fd], [], [], remaining)[0]:
                break
            self.pending.extend(os.read(self.fd, 4096))

    def command(self, opcode, data=b""):
        frame = struct.pack("<BHH", 0xa1, opcode, len(data)) + data
        if os.write(self.fd, frame) != len(frame):
            raise OSError(f"{self.path}: short DLI write")
        for event, body in self.events(time.monotonic() + 3):
            if event in (1, 2) and len(body) >= 4 and int.from_bytes(body[:2], "little") == opcode:
                print(f"{self.path} DLI {opcode:#06x} event {event:#06x}: {body.hex()}", flush=True)
                if body[3]:
                    raise RuntimeError(f"{self.path} DLI {opcode:#06x}: status {body[3]:#04x}")
                if event == 2:
                    return body[4:]
        raise TimeoutError(f"{self.path} DLI {opcode:#06x}: response timeout")

    def set_announce(self, marker):
        address = self.command(self.READ_ADDRESS)
        if len(address) != 6:
            raise RuntimeError(f"{self.path}: unexpected address response {address.hex()}")
        params = bytearray(49)
        params[:3] = bytes((1, 3, 0))  # handle, announce mode, negotiable T role
        params[3:9] = (200).to_bytes(3, "little") * 2
        params[9] = 7  # All three announce channels
        params[12:18] = address
        params[25] = 0x7f  # Controller chooses transmit power
        params[34] = 1
        struct.pack_into("<HHHH", params, 37, 100, 100, 0, 500)
        self.command(self.ANNOUNCE_PARAMS, params)
        data = local_name(marker)
        self.command(self.ANNOUNCE_DATA, bytes((1, 3, len(data))) + data)

    def exchange(self, receiver):
        marker = token("SLE")
        self.set_announce(marker)
        receiver.command(self.SEEK_PARAMS, struct.pack("<BBBBHH", 0, 0, 1, 1, 100, 100))
        self.command(self.ANNOUNCE_ENABLE, bytes((1, 1, 0, 0, 0)))
        try:
            receiver.command(self.SEEK_ENABLE, bytes((1, 0)))
            try:
                for event, data in receiver.events(time.monotonic() + 12):
                    if event == 0x180b and local_name(marker) in data:
                        print(f"SLE {self.path} -> {receiver.path}: {marker.decode()} (event {event:#06x})", flush=True)
                        return
                raise TimeoutError(f"{receiver.path} did not hear {marker.decode()}")
            finally:
                receiver.command(self.SEEK_ENABLE, bytes((0, 0)))
        finally:
            self.command(self.ANNOUNCE_ENABLE, bytes((0, 1, 0, 0, 0)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("hci", nargs=2, type=int)
    parser.add_argument("--protocol", choices=("both", "ble", "sle"), default="both")
    parser.add_argument("--sle-devices", nargs=2, default=("/dev/hwsle", "/dev/hwsle1"))
    args = parser.parse_args()
    if args.hci[0] == args.hci[1]:
        parser.error("two different HCI indices are required")

    failed = False
    if args.protocol != "sle":
        try:
            with Mgmt() as mgmt:
                for index in args.hci:
                    mgmt.ready(index)
                mgmt.exchange(*args.hci)
                mgmt.exchange(*reversed(args.hci))
        except (OSError, RuntimeError, StopIteration) as exc:
            print(f"BLE test failed: {exc}", flush=True)
            failed = True

    if args.protocol != "ble":
        try:
            with ExitStack() as stack:
                first, second = (stack.enter_context(Sle(path)) for path in args.sle_devices)
                first.exchange(second)
                second.exchange(first)
        except (OSError, RuntimeError) as exc:
            print(f"SLE test failed: {exc}", flush=True)
            failed = True
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
