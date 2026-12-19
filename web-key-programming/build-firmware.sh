#!/bin/sh
# Builds the firmware for every board, signed with your key, and puts
# the update images and firmware.json in web-key-programming/firmware/, where
# the setup page offers them to remotes running an older version.
#
# Raise the version in VERSION first: a remote is only offered a newer one.
set -e
cd "$(dirname "$0")/.."

boards="cowboy_remote nrf52dk/nrf52832"
for board in $boards; do
	./west.sh build -p -b "$board" -d "build-release-$(echo "$board" | tr / _)"
done

python3 -I - $boards <<'PY'
import hashlib, json, os, re, struct, sys

out = 'web-key-programming/firmware'
os.makedirs(out, exist_ok=True)
for name in os.listdir(out):
    if name.endswith('.bin'):
        os.remove(os.path.join(out, name))

firmware = []
for board in sys.argv[1:]:
    build = 'build-release-' + board.replace('/', '_')
    image = open(f'{build}/cowboy-remote-ble/zephyr/zephyr.signed.bin', 'rb').read()
    marker = re.search(rb'cowboy-remote ([\w/.-]+) (\d+\.\d+\.\d+[\w.+-]*)', image)
    # The firmware names its board in full, like cowboy_remote/nrf52832.
    assert marker and marker[1].decode().split('/')[0] == board.split('/')[0], \
        f'{board}: no firmware id in the image'
    target, version = marker[1].decode(), marker[2].decode()
    major, minor, revision = struct.unpack_from('<BBH', image, 20)
    assert version.startswith(f'{major}.{minor}.{revision}'), f'{board}: version mismatch'
    file = f"{board.split('/')[0]}-{version}.bin"
    open(os.path.join(out, file), 'wb').write(image)
    firmware.append({'board': target, 'version': version, 'file': file, 'size': len(image),
                     'sha256': hashlib.sha256(image).hexdigest()})
    print(f'{target}: {version}, {len(image)} bytes -> {out}/{file}')

with open(os.path.join(out, 'firmware.json'), 'w') as f:
    json.dump({'firmware': firmware}, f, indent=2)
    f.write('\n')
PY
