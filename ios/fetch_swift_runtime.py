#!/usr/bin/env python3
"""Puts the iOS libswift*.dylib (arm64) of the swift.org 5.5.3 toolchain into ios/swiftrt. Runs on Linux; needs bsdtar."""
import pathlib, shutil, struct, subprocess, sys, tempfile

URL = 'https://download.swift.org/swift-5.5.3-release/xcode/swift-5.5.3-RELEASE/swift-5.5.3-RELEASE-osx.pkg'

def thin_arm64(data):
    """The arm64 (not arm64e) slice of a fat or thin Mach-O, or None."""
    if data[:4] == b'\xca\xfe\xba\xbe':
        for i in range(struct.unpack_from('>I', data, 4)[0]):
            cpu, sub, off, size, _ = struct.unpack_from('>5I', data, 8 + 20 * i)
            if cpu == 0x0100000C and (sub & 0x00FFFFFF) != 2:
                return data[off:off + size]
        return None
    if data[:4] == b'\xcf\xfa\xed\xfe':
        cpu, sub = struct.unpack_from('<II', data, 4)
        return data if cpu == 0x0100000C and (sub & 0x00FFFFFF) != 2 else None
    return None

def main():
    out = pathlib.Path('ios/swiftrt'); out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        pkg = pathlib.Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else tmp / 'toolchain.pkg'
        if len(sys.argv) <= 1:
            subprocess.run(['curl', '-fL', '--retry', '3', '-o', str(pkg), URL], check=True)
        subprocess.run(['bsdtar', '-xf', str(pkg), '-C', str(tmp)], check=True)
        payloads = sorted(tmp.rglob('Payload'), key=lambda p: -p.stat().st_size)
        if not payloads:
            sys.exit('no Payload in the toolchain package')
        root = tmp / 'root'; root.mkdir()
        subprocess.run(['bsdtar', '-xf', str(payloads[0]), '-C', str(root)], check=True)
        # swift/iphoneos is the standard library; swift-5.5/iphoneos adds the back-deployed concurrency library
        for directory in ('swift', 'swift-5.5', 'swift-5.0'):
            for lib in sorted(root.glob(f'**/lib/{directory}/iphoneos/libswift*.dylib')):
                target = out / lib.name
                if target.exists() or not lib.is_file():
                    continue
                data = thin_arm64(lib.read_bytes())
                if data is None:
                    print('skip (no arm64):', lib.name); continue
                target.write_bytes(data)
                print(f'{lib.name}  {len(data) >> 10} KiB  from {directory}')
    if not (out / 'libswiftCore.dylib').is_file():
        sys.exit('libswiftCore.dylib for arm64 was not found in the toolchain')

main()
