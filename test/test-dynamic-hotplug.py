#!/usr/bin/env python3
"""Validate real WS73E removal, open-descriptor cleanup and re-enumeration."""

import errno
import os
from pathlib import Path
import select
import subprocess
import sys
import time


USB = Path("/sys/bus/usb/devices")


def topology():
    nodes = {}
    for path in sorted(USB.glob("*:1.0")):
        if (path / "driver").resolve().name != "ws73e":
            continue
        hci = list((path / "bluetooth").glob("hci*"))
        sle = list((path / "misc").glob("hwsle*"))
        if len(hci) == len(sle) == 1 and Path("/dev", sle[0].name).is_char_device():
            nodes[path.name.split(":")[0]] = (hci[0].name, sle[0].name)
    return nodes


def wait_for(check, timeout=120):
    until = time.monotonic() + timeout
    while time.monotonic() < until:
        if result := check():
            return result
        time.sleep(0.2)
    raise TimeoutError("waiting for the expected USB topology change")


def radio_pair(a, b):
    script = Path(__file__).with_name("test-native-radio.py")
    subprocess.run([sys.executable, "-u", script, a[0][3:], b[0][3:], "--sle-devices",
                    f"/dev/{a[1]}", f"/dev/{b[1]}"], check=True)


def main():
    initial = wait_for(lambda: nodes if len(nodes := topology()) >= 4 else None, timeout=20)
    print("INITIAL_TOPOLOGY", initial, flush=True)
    nodes = iter(initial.values())
    for a, b in zip(nodes, nodes):
        radio_pair(a, b)
    opened = {}
    try:
        for port, (_, sle) in initial.items():
            opened[port] = os.open(f"/dev/{sle}", os.O_RDWR | os.O_NONBLOCK | os.O_CLOEXEC)
        print("WAIT_PHYSICAL_UNPLUG", flush=True)
        missing = wait_for(lambda: set(initial) - {p for p in initial if (USB / p).exists()})
        if len(missing) != 1:
            raise RuntimeError(f"expected one physical disconnect, saw {sorted(missing)}")
        (removed,) = missing
        survivors = {p: nodes for p, nodes in initial.items() if p != removed}
        wait_for(lambda: topology() == survivors, timeout=10)
        old_hci, old_sle = initial[removed]
        if Path("/sys/class/bluetooth", old_hci).exists() or Path("/dev", old_sle).exists():
            raise RuntimeError("removed device still has its HCI or SLE node")
        fd = opened[removed]
        poll = select.poll()
        poll.register(fd, select.POLLIN | select.POLLHUP | select.POLLERR)
        if not any(flags & select.POLLHUP for _, flags in poll.poll(1000)):
            raise RuntimeError("an open SLE descriptor did not report hangup")
        try:
            os.read(fd, 128)
        except OSError as exc:
            if exc.errno != errno.ENODEV:
                raise
        else:
            raise RuntimeError("an open SLE descriptor did not return ENODEV")
        print(f"REMOVED {removed}: {old_hci} and /dev/{old_sle}; open descriptor HUP/ENODEV", flush=True)
    finally:
        for fd in opened.values():
            os.close(fd)

    print("SURVIVORS_UNCHANGED", survivors, flush=True)
    first, second = list(survivors.values())[:2]
    radio_pair(first, second)
    print("WAIT_PHYSICAL_REPLUG", flush=True)

    def resumed():
        updated = topology()
        if any(updated.get(port) != nodes for port, nodes in survivors.items()):
            raise RuntimeError(f"a surviving controller changed: {updated}")
        if len(updated) == len(initial):
            return updated
        return None

    updated = wait_for(resumed)
    (new_port,) = set(updated) - set(survivors)
    print("REPLUGGED", new_port, updated[new_port], flush=True)
    radio_pair(updated[new_port], first)
    print("HOTPLUG_PASS", updated, flush=True)


if __name__ == "__main__":
    main()
