#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "$0")"

[[ $EUID == 0 ]]
start=$(date '+%Y-%m-%d %H:%M:%S')
trap 'journalctl -k --since "$start" --no-pager -g "ws73e|Oops:|BUG:|hci[0-9]+: Opcode" || true' EXIT

expected=0
for f in /sys/bus/usb/devices/*/idProduct; do
    if [[ $(cat "$f") == 3733 && $(cat "${f%/*}/idVendor") == ffff ]]; then
        expected=$((expected + 1))
    fi
done
[[ $expected -ge 2 ]]

if [[ ${1:-} == --try-module ]]; then
    stage=$(mktemp -d)
    install -m600 dynamic/ws73e.ko "$stage/ws73e.ko"
    "/usr/lib/modules/$(uname -r)/build/scripts/sign-file" sha256 \
        /var/lib/dkms/mok.key /var/lib/dkms/mok.pub "$stage/ws73e.ko"
    for module in ws73e sle_soc_ws73e1 ble_soc_ws73e1 plat_soc_ws73e1 sle_soc ble_soc plat_soc; do
        if [[ -d /sys/module/$module ]]; then modprobe -r "$module"; fi
    done
    modprobe bluetooth
    insmod "$stage/ws73e.ko"
    rm "$stage/ws73e.ko"
    rmdir "$stage"
fi

device_map() {
    local p parent hci sle
    for p in /sys/bus/usb/devices/*:1.0; do
        [[ -L $p/driver && $(basename "$(readlink -f "$p/driver")") == ws73e ]] || continue
        parent=$(readlink -f "$p")
        for hci in "$parent"/bluetooth/hci*; do
            [[ -d $hci ]] || continue
            for sle in "$parent"/misc/hwsle*; do
                [[ -c /dev/${sle##*/} ]] || continue
                printf '%s\t%s\t%s\n' "${p##*/}" "${hci##*/}" "/dev/${sle##*/}"
            done
        done
    done
}

for _ in {1..80}; do
    mapfile -t nodes < <(device_map)
    ((${#nodes[@]} == expected)) && break
    sleep 0.25
done
printf '%s\n' "${nodes[@]}"
if ((${#nodes[@]} != expected)); then
    printf 'Expected %s physical WS73E devices, found %s with both interfaces.\n' "$expected" "${#nodes[@]}" >&2
    exit 1
fi

result=0
for ((i = 0; i + 1 < expected; i += 2)); do
    read -r port_a hci_a sle_a <<< "${nodes[i]}"
    read -r port_b hci_b sle_b <<< "${nodes[i+1]}"
    printf 'Testing %s and %s over the air\n' "$port_a" "$port_b"
    python3 -u ./test-native-radio.py "${hci_a#hci}" "${hci_b#hci}" --sle-devices "$sle_a" "$sle_b" || result=1
done
exit "$result"
