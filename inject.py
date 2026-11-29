#!/usr/bin/env python3
"""手工 dylib 注入：给 IPA 主可执行文件加一条 LC_LOAD_DYLIB（写进 Mach-O 头后的零填充区，不移动任何字节），
并把 dylib 放进 Payload/<App>.app/Frameworks/。签名由安装侧（LiveContainer/SideStore）在装机时统一重签。
用法：inject.py <源IPA> <dylib> <输出IPA>
Manual dylib injection: adds one LC_LOAD_DYLIB to the IPA's main executable (written into the zero
padding after the Mach-O load commands; nothing else moves) and drops the dylib into Frameworks/.
Re-signing is left to the installer (LiveContainer/SideStore), as with Cyan/Azule output.
Usage: inject.py <source.ipa> <dylib> <output.ipa>
"""
import plistlib
import struct
import sys
import zipfile

src, dylib_path, out = sys.argv[1], sys.argv[2], sys.argv[3]
zin = zipfile.ZipFile(src)
apps = [n for n in zin.namelist() if n.startswith("Payload/") and n.endswith(".app/Info.plist")]
if len(apps) != 1:
    raise SystemExit(f"expected exactly one .app, got {apps}")
app = apps[0][: -len("Info.plist")]
exe_name = plistlib.loads(zin.read(apps[0]))["CFBundleExecutable"]
exe_path = app + exe_name
exe = bytearray(zin.read(exe_path))
magic, _, _, filetype, ncmds, sizeofcmds, _, _ = struct.unpack("<IIIIIIII", exe[:32])
if magic != 0xFEEDFACF or filetype != 2:
    raise SystemExit("main executable is not a 64-bit MH_EXECUTE")
load_name = ("@executable_path/Frameworks/" + dylib_path.rsplit("/", 1)[-1]).encode()
cmdsize = (24 + len(load_name) + 1 + 7) & ~7
end = 32 + sizeofcmds
if exe[end : end + cmdsize] != b"\0" * cmdsize:
    raise SystemExit("no zero padding after load commands; cannot inject without shifting")
exe[end : end + cmdsize] = (
    struct.pack("<IIIIII", 0xC, cmdsize, 24, 2, 0, 0)
    + load_name
    + b"\0" * (cmdsize - 24 - len(load_name))
)
struct.pack_into("<II", exe, 16, ncmds + 1, sizeofcmds + cmdsize)
target = app + "Frameworks/" + dylib_path.rsplit("/", 1)[-1]
with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as zout:
    for item in zin.infolist():
        zout.writestr(item, bytes(exe) if item.filename == exe_path else zin.read(item.filename))
    zout.writestr(target, open(dylib_path, "rb").read(), zipfile.ZIP_DEFLATED)
print(f"injected {load_name.decode()} into {exe_path}; dylib at {target}")
