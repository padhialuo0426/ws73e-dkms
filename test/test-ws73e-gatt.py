#!/usr/bin/env python3
"""Pairwise GATT write/read tests using two real BlueZ adapters."""

import argparse
import itertools
from pathlib import Path
import secrets
import select
import signal
import subprocess
import sys
import time
import uuid

import dbus
import dbus.service
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib


BLUEZ = "org.bluez"
OBJECTS = "org.freedesktop.DBus.ObjectManager"
PROPS = "org.freedesktop.DBus.Properties"
ADAPTER = f"{BLUEZ}.Adapter1"
DEVICE = f"{BLUEZ}.Device1"
SERVICE = f"{BLUEZ}.GattService1"
CHAR = f"{BLUEZ}.GattCharacteristic1"
ADVERTISEMENT = f"{BLUEZ}.LEAdvertisement1"
APP_PATH = "/org/ws73e/gatt"
SERVICE_PATH = f"{APP_PATH}/service0"
CHAR_PATH = f"{SERVICE_PATH}/char0"
ADV_PATH = "/org/ws73e/advertisement"


def wait_for(check, description, timeout=15):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = check()
        if result:
            return result
        time.sleep(0.15)
    raise TimeoutError(description)


def adapter_path(name):
    return f"/org/bluez/{name}"


def address_name(path):
    return path.rsplit("/", 1)[-1].removeprefix("dev_").replace("_", ":")


class PropertiesObject(dbus.service.Object):
    def __init__(self, bus, path, interface, properties):
        super().__init__(bus, path)
        self.properties = {interface: properties}

    @dbus.service.method(PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, interface):
        return self.properties.get(interface, {})


class Application(dbus.service.Object):
    def __init__(self, bus, service, characteristic):
        super().__init__(bus, APP_PATH)
        self.children = {SERVICE_PATH: service.properties, CHAR_PATH: characteristic.properties}

    @dbus.service.method(OBJECTS, out_signature="a{oa{sa{sv}}}")
    def GetManagedObjects(self):
        return self.children


class Characteristic(PropertiesObject):
    def __init__(self, bus, char_uuid, uplink, downlink):
        super().__init__(bus, CHAR_PATH, CHAR, {
            "UUID": char_uuid,
            "Service": dbus.ObjectPath(SERVICE_PATH),
            "Flags": dbus.Array(["read", "write"], signature="s"),
        })
        self.uplink, self.downlink = uplink, downlink
        self.link = None

    @dbus.service.method(CHAR, in_signature="aya{sv}")
    def WriteValue(self, value, options):
        link = str(options.get("device", ""))
        if not link or options.get("offset", 0) or bytes(value) != self.uplink:
            raise dbus.exceptions.DBusException("Unexpected uplink", name=f"{BLUEZ}.Error.Failed")
        self.link = link
        print(f"GATT_SERVER_WRITE {self.link} {bytes(value).hex()}", flush=True)

    @dbus.service.method(CHAR, in_signature="a{sv}", out_signature="ay")
    def ReadValue(self, options):
        if not self.link or str(options.get("device", "")) != self.link:
            raise dbus.exceptions.DBusException("Uplink not verified", name=f"{BLUEZ}.Error.Failed")
        print(f"GATT_SERVER_READ {self.link} {self.downlink.hex()}", flush=True)
        return dbus.ByteArray(self.downlink[int(options.get("offset", 0)):])


class Advertisement(PropertiesObject):
    def __init__(self, bus, svc_uuid):
        super().__init__(bus, ADV_PATH, ADVERTISEMENT, {
            "Type": "peripheral",
            "ServiceUUIDs": dbus.Array([svc_uuid], signature="s"),
        })

    @dbus.service.method(ADVERTISEMENT)
    def Release(self):
        pass


def serve(adapter, svc_uuid, char_uuid, uplink, downlink):
    DBusGMainLoop(set_as_default=True)
    bus = dbus.SystemBus()
    loop = GLib.MainLoop()
    service = PropertiesObject(bus, SERVICE_PATH, SERVICE, {"UUID": svc_uuid, "Primary": True})
    characteristic = Characteristic(bus, char_uuid, bytes.fromhex(uplink), bytes.fromhex(downlink))
    app = Application(bus, service, characteristic)
    adv = Advertisement(bus, svc_uuid)
    obj = bus.get_object(BLUEZ, adapter_path(adapter))
    manager = dbus.Interface(obj, f"{BLUEZ}.GattManager1")
    advertiser = dbus.Interface(obj, f"{BLUEZ}.LEAdvertisingManager1")
    failures = []

    def failed(exc):
        failures.append(exc)
        print(f"GATT_SERVER_ERROR {exc}", flush=True)
        loop.quit()

    def advertise():
        advertiser.RegisterAdvertisement(ADV_PATH, {},
                                         reply_handler=lambda: print("GATT_SERVER_READY", flush=True),
                                         error_handler=failed)

    manager.RegisterApplication(APP_PATH, {}, reply_handler=advertise, error_handler=failed)
    signal.signal(signal.SIGTERM, lambda *_: GLib.idle_add(loop.quit))
    loop.run()
    return int(bool(failures))


def gatt_pair(server, client):
    service, char = str(uuid.uuid4()), str(uuid.uuid4())
    uplink, downlink = secrets.token_bytes(18), secrets.token_bytes(18)
    cmd = [sys.executable, str(Path(__file__).resolve()), "--serve", server, service, char,
           uplink.hex(), downlink.hex()]
    daemon = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0)
    records = []
    discovering = False
    peer = None
    bus = dbus.SystemBus()
    objects = dbus.Interface(bus.get_object(BLUEZ, "/"), OBJECTS)
    client_path = adapter_path(client)
    adapter = dbus.Interface(bus.get_object(BLUEZ, client_path), ADAPTER)

    try:
        if not select.select([daemon.stdout], [], [], 10)[0]:
            raise TimeoutError("GATT server did not start")
        ready = daemon.stdout.readline().decode().strip()
        if ready != "GATT_SERVER_READY":
            raise RuntimeError(ready or "GATT server exited without registering")
        print(f"GATT_ADVERTISING {server} {service}", flush=True)
        adapter.SetDiscoveryFilter({"Transport": "le", "UUIDs": [service]})
        adapter.StartDiscovery()
        discovering = True

        def find_device():
            for path, interfaces in objects.GetManagedObjects().items():
                props = interfaces.get(DEVICE, {})
                if str(path).startswith(client_path + "/dev_") and service in props.get("UUIDs", []):
                    return str(path)
            return None

        peer_path = wait_for(find_device, f"{client} did not discover the test service", 20)
        print(f"GATT_DISCOVERED {client} {peer_path}", flush=True)
        peer_object = bus.get_object(BLUEZ, peer_path)
        peer = dbus.Interface(peer_object, DEVICE)
        peer.Connect(timeout=18)
        print(f"GATT_CONNECTED {client} {peer_path}", flush=True)

        def find_characteristic():
            tree = objects.GetManagedObjects()
            state = tree.get(peer_path, {}).get(DEVICE, {})
            if state.get("Connected") and state.get("ServicesResolved"):
                for path, interfaces in tree.items():
                    if str(path).startswith(peer_path + "/") and interfaces.get(CHAR, {}).get("UUID") == char:
                        return str(path)
            return None

        char_path = wait_for(find_characteristic, "GATT characteristic discovery failed")
        print(f"GATT_RESOLVED {client} {char_path}", flush=True)
        remote = dbus.Interface(bus.get_object(BLUEZ, char_path), CHAR)
        remote.WriteValue(dbus.ByteArray(uplink), {"type": "request"}, timeout=8)
        received = bytes(remote.ReadValue({}, timeout=8))
        if received != downlink:
            raise RuntimeError(f"wrong GATT read value {received.hex()}")
        for _ in range(2):
            if not select.select([daemon.stdout], [], [], 8)[0]:
                break
            records.append(daemon.stdout.readline().decode().strip())
        for operation, payload in (("WRITE", uplink), ("READ", downlink)):
            if not any(line.startswith(f"GATT_SERVER_{operation} {adapter_path(server)}/dev_") and
                       line.endswith(payload.hex()) for line in records):
                raise RuntimeError(f"server did not confirm {operation.lower()}: {records}")
        print(f"GATT_PASS {client}->{server} write={uplink.hex()} "
              f"{server}->{client} read={received.hex()} peer={address_name(peer_path)}", flush=True)
    finally:
        if peer is not None:
            try:
                peer.Disconnect(timeout=4)
            except dbus.DBusException:
                pass
        if discovering:
            try:
                adapter.StopDiscovery(timeout=4)
            except dbus.DBusException:
                pass
        if daemon.poll() is None:
            daemon.terminate()
        try:
            tail = daemon.communicate(timeout=4)[0]
        except subprocess.TimeoutExpired:
            daemon.kill()
            tail = daemon.communicate()[0]
        for line in records:
            print(line, flush=True)
        if tail:
            print(tail.decode(errors="replace").strip(), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serve", nargs=5)
    parser.add_argument("adapters", nargs="*")
    args = parser.parse_args()
    if args.serve:
        return serve(*args.serve)
    if len(args.adapters) < 2 or len(set(args.adapters)) != len(args.adapters):
        parser.error("pass at least two distinct HCI adapter names")
    failures = 0
    for a, b in itertools.combinations(args.adapters, 2):
        try:
            gatt_pair(a, b)
        except (dbus.DBusException, OSError, RuntimeError) as exc:
            print(f"GATT_FAIL {a} {b} {exc}", flush=True)
            failures += 1
    return int(bool(failures))


if __name__ == "__main__":
    raise SystemExit(main())
