#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "$0")"

[[ $EUID == 0 ]]
hci=()
sle=()
for attempt in {1..80}; do
    hci=()
    sle=()
    for interface in /sys/bus/usb/devices/*:1.0; do
        [[ -L $interface/driver && $(basename "$(readlink -f "$interface/driver")") == ws73e ]] || continue
        for controller in "$interface"/bluetooth/hci*; do
            [[ -d $controller ]] || continue
            for node in "$interface"/misc/hwsle*; do
                [[ -c /dev/${node##*/} ]] || continue
                hci+=("${controller##*/}")
                sle+=("/dev/${node##*/}")
            done
        done
    done
    ((${#hci[@]} == 4)) && break
    sleep 0.25
done
if ((${#hci[@]} != 4)); then
    printf 'Expected four WS73E interfaces, found %s.\n' "${#hci[@]}" >&2
    exit 1
fi
for i in "${!hci[@]}"; do
    printf 'DONGLE %s %s\n' "${hci[i]}" "${sle[i]}"
done

ssap_status=0
gatt_status=0
python3 -Bu ./test-ws73e-ssap.py "${sle[@]}" || ssap_status=$?
python3 -Bu ./test-ws73e-gatt-hci.py "${hci[@]#hci}" || gatt_status=$?
printf 'MATRIX_EXIT SSAP=%d GATT=%d\n' "$ssap_status" "$gatt_status"
exit $((ssap_status || gatt_status))
