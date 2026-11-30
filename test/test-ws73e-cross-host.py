#!/usr/bin/env python3
"""Run the server or client end of the WS73E BLE and SLE air-link tests."""

import argparse
from contextlib import suppress
from hashlib import sha256
import importlib.util
from pathlib import Path
import struct
import time
from types import SimpleNamespace
from urllib.error import HTTPError
from urllib.request import Request, urlopen


def load_test(filename):
    path = Path(__file__).with_name(filename)
    spec = importlib.util.spec_from_file_location(path.stem, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


gatt = load_test("test-ws73e-gatt-hci.py")
ssap = load_test("test-ws73e-ssap.py")


def announce_address(args, protocol, address):
    """The wired rendezvous carries controller addresses only."""
    endpoint = f"{args.rendezvous}/{protocol}-{args.role}"
    data = f"{args.run}:{address.hex()}".encode()
    with urlopen(Request(endpoint, data, method="PUT"), timeout=4):
        pass
    other = "client" if args.role == "server" else "server"
    until = time.monotonic() + 35
    while time.monotonic() < until:
        try:
            with urlopen(f"{args.rendezvous}/{protocol}-{other}", timeout=4) as reply:
                run, _, address_hex = reply.read().decode().partition(":")
            if run == args.run:
                address = bytes.fromhex(address_hex)
                if len(address) == 6:
                    return address
        except HTTPError as exc:
            if exc.code != 404:
                raise
        time.sleep(0.2)
    raise TimeoutError(f"{protocol}: peer address not published")


def test_value(args, tag, size):
    return sha256(f"{args.run}:{tag}".encode()).digest()[:size]


def exchange(args, send, receive, operations):
    for request, response in operations:
        if args.role == "server":
            observed = receive(request[0])
            if observed != request:
                raise RuntimeError(f"request mismatch: {observed.hex()}")
            send(response)
        else:
            send(request)
            observed = receive(response[0])
            if observed != response:
                raise RuntimeError(f"response mismatch: {observed.hex()}")


def check_ble(args):
    uplink, downlink = (test_value(args, f"ble-{direction}", 18) for direction in ("up", "down"))
    svc, char = (test_value(args, f"ble-{which}", 16) for which in ("service", "characteristic"))
    handle = gatt.ATT_ENTRY
    operations = (
        (struct.pack("<BHHH", 0x10, 1, 0xffff, 0x2800), struct.pack("<BBHH", 0x11, 20, 1, handle) + svc),
        (struct.pack("<BHHH", 0x08, 1, handle, 0x2803), struct.pack("<BBHBH", 0x09, 21, 2, 0x0a, handle) + char),
        (struct.pack("<BH", 0x12, handle) + uplink, b"\x13"),
        (struct.pack("<BH", 0x0a, handle), b"\x0b" + downlink),
    )
    server = args.role == "server"
    with gatt.radio.Mgmt() as mgmt, gatt.Hci(args.hci, mgmt, args.trace) as hci:
        hci.prepare()
        if server:
            hci.advertise()
        print(f"BLE_READY {args.role} hci{args.hci} {hci.address[::-1].hex(':')}", flush=True)
        peer_address = announce_address(args, "ble", hci.address)
        peer = SimpleNamespace(index="remote", address=peer_address)
        try:
            if not server:
                hci.connect(peer)
            hci.connection(peer, int(server))
            exchange(args, hci.att_send, hci.att_receive, operations)
            print(f"BLE_GATT_PASS {args.role} write={uplink.hex()} read={downlink.hex()}", flush=True)
            if not server:
                hci.command(0x0406, struct.pack("<HB", hci.handle, 0x13))
            hci.receive(lambda packet: packet[:2] == b"\x04\x05", "disconnect event", 5)
        finally:
            if server:
                with suppress(RuntimeError, OSError):
                    hci.command(0x200a, b"\x00")
            elif hci.handle is None:
                with suppress(RuntimeError, OSError):
                    hci.command(0x200e)


def check_sle(args):
    uplink, downlink = (test_value(args, f"sle-{direction}", 16) for direction in ("up", "down"))
    item = struct.pack("<HB", ssap.PROPERTY_HANDLE, 0)
    operations = (
        (struct.pack("<BBHH", 0x02, 0x03, 64, 1), struct.pack("<BBHH", 0x03, 0x03, 64, 1)),
        (b"\x0d\x03" + item + uplink, b"\x0e\x03"),
        (b"\x08\x03" + item, b"\x09\x03" + downlink),
    )
    server = args.role == "server"
    with ssap.Peer(args.sle, args.trace) as dev:
        address = dev.address()
        if server:
            dev.announce(address)
        print(f"SLE_READY {args.role} {args.sle} {address.hex(':')}", flush=True)
        peer_address = announce_address(args, "sle", address)
        try:
            if not server:
                dev.connect(peer_address)
            dev.connection(peer_address)
            exchange(args, dev.ssap_send, dev.ssap_receive, operations)
            print(f"SLE_SSAP_PASS {args.role} write={uplink.hex()} read={downlink.hex()}", flush=True)
            if server:
                with suppress(TimeoutError):
                    dev.receive(lambda kind, code, body: kind == ssap.DLI_EVENT and code == ssap.LINK_RELEASE,
                                "link release", 3)
            else:
                dev.disconnect()
        finally:
            if server:
                with suppress(RuntimeError, OSError):
                    dev.command(ssap.ANNOUNCE_ENABLE, bytes((0, 1, 0, 0, 0)))
            elif dev.handle is not None:
                with suppress(RuntimeError, OSError):
                    dev.disconnect()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("role", choices=("server", "client"))
    parser.add_argument("--hci", type=int, required=True)
    parser.add_argument("--sle", required=True)
    parser.add_argument("--rendezvous", required=True)
    parser.add_argument("--run", required=True)
    parser.add_argument("--trace", action="store_true")
    args = parser.parse_args()

    failed = False
    for protocol, check in (("BLE_GATT", check_ble), ("SLE_SSAP", check_sle)):
        try:
            check(args)
        except (OSError, RuntimeError, ValueError) as exc:
            print(f"{protocol}_FAIL {args.role}: {exc}", flush=True)
            failed = True
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
