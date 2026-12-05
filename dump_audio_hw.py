import os, re, struct, zipfile

for path in ["roms/ctk2100.zip", "ctk2100.zip"]:
    if os.path.exists(path):
        with zipfile.ZipFile(path) as z:
            rom = next(z.read(i) for i in z.infolist() if i.file_size == 2 * 1024 * 1024)
        break

try:
    from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB
    _md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
except ImportError:
    _md = None

def dump_hw(title, addr, length):
    print(f"\n=== {title} ({addr:08X}) ===")
    off0 = addr - 0x18000000
    code = rom[off0 : off0 + length]
    if _md:
        pos = 0
        while pos < len(code):
            insns = list(_md.disasm(code[pos:], addr + pos))
            if insns:
                for insn in insns:
                    note = ""
                    if insn.mnemonic == "ldr" and "[pc" in insn.op_str:
                        m = re.search(r"\[pc(?:,\s*#(-?(?:0x)?[0-9a-fA-F]+))?\]", insn.op_str)
                        if m:
                            disp = int(m.group(1), 0) if m.group(1) else 0
                            taddr = ((insn.address + 4) & ~3) + disp
                            if 0x18000000 <= taddr <= 0x181FFFFC:
                                note = f" ; =0x{u32(taddr):08X}"
                    print(f"  {insn.address:08X}: {insn.mnemonic:8s} {insn.op_str}{note}")
                    pos += insn.size
            else:
                hw = struct.unpack_from("<H", code, pos)[0]
                print(f"  {addr+pos:08X}: .hword   0x{hw:04X}")
                pos += 2
        return
    for off in range(0, length, 16):
        chunk = code[off : off + 16]
        hws = " ".join(f"{struct.unpack_from('<H', chunk, i)[0]:04X}" for i in range(0, len(chunk), 2))
        wds = " ".join(f"{struct.unpack_from('<I', chunk, i)[0]:08X}" for i in range(0, len(chunk), 4))
        print(f"  {addr+off:08X}: {hws:40s} | {wds}")

# Custom instructions for dumping go here