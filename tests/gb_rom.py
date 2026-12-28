"""
Helpers to build Game Boy test cartridges without any external tools: a valid header (Nintendo logo,
checksums) and a tiny assembler covering the instructions the tests need.
"""
import struct

LOGO = bytes([
    0xCE, 0xED, 0x66, 0x66, 0xCC, 0x0D, 0x00, 0x0B, 0x03, 0x73, 0x00, 0x83, 0x00, 0x0C, 0x00, 0x0D,
    0x00, 0x08, 0x11, 0x1F, 0x88, 0x89, 0x00, 0x0E, 0xDC, 0xCC, 0x6E, 0xE6, 0xDD, 0xDD, 0xD9, 0x99,
    0xBB, 0xBB, 0x67, 0x63, 0x6E, 0x0E, 0xEC, 0xCC, 0xDD, 0xDC, 0x99, 0x9F, 0xBB, 0xB9, 0x33, 0x3E])

R8 = {"b": 0, "c": 1, "d": 2, "e": 3, "h": 4, "l": 5, "(hl)": 6, "a": 7}


class Asm:
    """Minimal 2-pass-free assembler: labels are resolved when .link() is called."""

    def __init__(self, org=0x150):
        self.org = org
        self.code = bytearray()
        self.labels = {}
        self.fix = []          # (offset, label, kind)  kind: 'abs16' | 'rel8'

    @property
    def pc(self):
        return self.org + len(self.code)

    def label(self, name):
        self.labels[name] = self.pc

    def db(self, *b):
        for x in b:
            self.code.append(x & 0xFF)

    def dw(self, v):
        self.db(v & 0xFF, v >> 8)

    def raw(self, data):
        self.code += bytes(data)

    # --- loads
    def ld_r_n(self, r, n):    self.db(0x06 | R8[r] << 3, n)
    def ld_r_r(self, d, s):    self.db(0x40 | R8[d] << 3 | R8[s])
    def ld_rr_nn(self, rr, nn): self.db({"bc": 0x01, "de": 0x11, "hl": 0x21, "sp": 0x31}[rr]); self.dw(nn)

    def ld_rr_label(self, rr, name):
        self.db({"bc": 0x01, "de": 0x11, "hl": 0x21, "sp": 0x31}[rr])
        self.fix.append((len(self.code), name, "abs16"))
        self.dw(0)

    def ld_a_mem(self, nn):    self.db(0xFA); self.dw(nn)
    def ld_mem_a(self, nn):    self.db(0xEA); self.dw(nn)
    def ldh_a(self, n):        self.db(0xF0, n & 0xFF)
    def ldh_mem(self, n):      self.db(0xE0, n & 0xFF)
    def ld_hli_a(self):        self.db(0x22)
    def ld_a_hli(self):        self.db(0x2A)
    def ld_hld_a(self):        self.db(0x32)
    def ld_a_de(self):         self.db(0x1A)
    def ld_a_bc(self):         self.db(0x0A)
    def ld_de_a(self):         self.db(0x12)
    def ld_bc_a(self):         self.db(0x02)

    # --- ALU
    def alu(self, op, r):      self.db(0x80 | {"add": 0, "adc": 1, "sub": 2, "sbc": 3, "and": 4, "xor": 5, "or": 6, "cp": 7}[op] << 3 | R8[r])
    def alu_n(self, op, n):    self.db(0xC6 | {"add": 0, "adc": 1, "sub": 2, "sbc": 3, "and": 4, "xor": 5, "or": 6, "cp": 7}[op] << 3, n)
    def inc(self, r):          self.db(0x04 | R8[r] << 3)
    def dec(self, r):          self.db(0x05 | R8[r] << 3)
    def inc16(self, rr):       self.db({"bc": 0x03, "de": 0x13, "hl": 0x23, "sp": 0x33}[rr])
    def dec16(self, rr):       self.db({"bc": 0x0B, "de": 0x1B, "hl": 0x2B, "sp": 0x3B}[rr])
    def add_hl(self, rr):      self.db({"bc": 0x09, "de": 0x19, "hl": 0x29, "sp": 0x39}[rr])
    def cb(self, op, r):       self.db(0xCB, op << 3 | R8[r])      # op 0..7 rotate/shift
    def cb_raw(self, b):       self.db(0xCB, b)
    def push(self, rr):        self.db({"bc": 0xC5, "de": 0xD5, "hl": 0xE5, "af": 0xF5}[rr])
    def pop(self, rr):         self.db({"bc": 0xC1, "de": 0xD1, "hl": 0xE1, "af": 0xF1}[rr])

    # --- control flow
    def _jump(self, op, name, kind):
        self.db(op)
        self.fix.append((len(self.code), name, kind))
        self.db(0) if kind == "rel8" else self.dw(0)

    def jp(self, name):        self._jump(0xC3, name, "abs16")
    def call(self, name):      self._jump(0xCD, name, "abs16")
    def jr(self, name):        self._jump(0x18, name, "rel8")
    def jr_nz(self, name):     self._jump(0x20, name, "rel8")
    def jr_z(self, name):      self._jump(0x28, name, "rel8")
    def jr_nc(self, name):     self._jump(0x30, name, "rel8")
    def jr_c(self, name):      self._jump(0x38, name, "rel8")
    def jp_nz(self, name):     self._jump(0xC2, name, "abs16")
    def ret(self):             self.db(0xC9)
    def reti(self):            self.db(0xD9)
    def nop(self):             self.db(0x00)
    def halt(self):            self.db(0x76)
    def di(self):              self.db(0xF3)
    def ei(self):              self.db(0xFB)
    def jp_hl(self):           self.db(0xE9)
    def call_abs(self, nn):    self.db(0xCD); self.dw(nn)
    def ld_sp_hl(self):        self.db(0xF9)
    def ld_mem_sp(self, nn):   self.db(0x08); self.dw(nn)
    def ld_sp_nn(self, nn):    self.db(0x31); self.dw(nn)
    def ld_hl_sp_e(self, e):   self.db(0xF8, e & 0xFF)
    def add_sp_e(self, e):     self.db(0xE8, e & 0xFF)
    def ld_hl_n(self, n):      self.db(0x36, n)

    def link(self):
        out = bytearray(self.code)
        for off, name, kind in self.fix:
            target = self.labels[name]
            if kind == "abs16":
                out[off] = target & 0xFF
                out[off + 1] = target >> 8
            else:
                rel = target - (self.org + off + 1)
                assert -128 <= rel <= 127, f"jr to {name} out of range ({rel})"
                out[off] = rel & 0xFF
        return bytes(out)


def make_cart(code, cart_type=0x03, ram_code=0x02, title=b"VNES TEST", rom_size=0x8000, vectors=None, org=0x150, logo=LOGO):
    """code: bytes placed at `org` (entry point is `NOP; JP org` at $0100). vectors: {addr: bytes} placed in ROM."""
    rom = bytearray(b"\xFF" * rom_size)
    rom[0x100:0x104] = bytes([0x00, 0xC3, org & 0xFF, org >> 8])
    rom[0x104:0x134] = logo
    t = title[:15].ljust(15, b"\x00")
    rom[0x134:0x143] = t
    rom[0x143] = 0x00
    rom[0x146] = 0x00
    rom[0x147] = cart_type
    rom[0x148] = {0x8000: 0, 0x10000: 1, 0x20000: 2, 0x40000: 3, 0x80000: 4}.get(rom_size, 0)
    rom[0x149] = ram_code
    rom[0x14A] = 0x01
    rom[0x14B] = 0x33
    rom[0x14C] = 0x00
    x = 0
    for i in range(0x134, 0x14D):
        x = (x - rom[i] - 1) & 0xFF
    rom[0x14D] = x
    rom[org:org + len(code)] = code
    for addr, data in (vectors or {}).items():
        rom[addr:addr + len(data)] = data
    g = sum(rom) - rom[0x14E] - rom[0x14F]
    rom[0x14E:0x150] = struct.pack(">H", g & 0xFFFF)
    return bytes(rom)
