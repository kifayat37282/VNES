#!/usr/bin/env python3
"""NESPC devices: a hand-assembled mapper 773 program drives bank RAM, blitter, MCU/SD and the port 2 adapter."""
import os, socket, struct, subprocess, sys, tempfile, time

OPS = {('lda','#'):0xA9,('lda','z'):0xA5,('lda','a'):0xAD,('ldx','#'):0xA2,('ldx','z'):0xA6,('ldy','#'):0xA0,
 ('sta','z'):0x85,('sta','a'):0x8D,('sta','ax'):0x9D,('lda','ax'):0xBD,('cmp','#'):0xC9,('cmp','z'):0xC5,('and','#'):0x29,
 ('inc','z'):0xE6,('adc','z'):0x65,('bit','a'):0x2C,('ror','z'):0x66}
IMP = {'lsr':0x4A,'dex':0xCA,'inx':0xE8,'clc':0x18,'rts':0x60,'sei':0x78,'txs':0x9A}
REL = {'bne':0xD0,'beq':0xF0,'bmi':0x30,'bpl':0x10}

def assemble(lines, org=0xC000):
    labels = {}
    for final in (False, True):
        out = bytearray()
        for ln in lines:
            if ln.endswith(':'): labels[ln[:-1]] = org + len(out); continue
            op, _, arg = ln.partition(' ')
            if op in IMP: out.append(IMP[op])
            elif op in REL:
                d = labels.get(arg, org) - (org + len(out) + 2) if final else 0
                assert -128 <= d < 128, ln
                out += bytes([REL[op], d & 255])
            elif op in ('jmp', 'jsr'): out += bytes([0x4C if op == 'jmp' else 0x20]) + struct.pack('<H', labels.get(arg, 0))
            elif arg[0] == '#': out += bytes([OPS[op, '#'], int(arg[1:], 0) & 255])
            else:
                x = arg.endswith(',x'); v = int(arg.replace(',x', ''), 0)
                if x: out += bytes([OPS[op, 'ax']]) + struct.pack('<H', v)
                elif v < 256: out += bytes([OPS[op, 'z'], v])
                else: out += bytes([OPS[op, 'a']]) + struct.pack('<H', v)
    return out, labels

def put(a, v): return [f'lda #{v}', f'sta {a}']
def mcu(*bs): return [l for b in bs for l in put(0x40F0, b)]
def cmd(c): return mcu(ord('+'), ord('+') ^ 255, c, c ^ 255)
def s(p): return [len(p), 0] + list(p.encode())

code = ['sei', 'ldx #0xff', 'txs']
# bank RAM
code += put(0x5010, 0x40) + put(0x8000, 0x5A) + put(0x5010, 0) + ['lda 0x8000', 'sta 0x20'] + put(0x5010, 0x40) + ['lda 0x8000', 'sta 0x21']
# blitter: fill 16x8 at 8,16 with colour 2; window read of that span's plane 1
for a, v in ((0x5020, 8), (0x5021, 16), (0x5022, 16), (0x5023, 8), (0x5026, 2), (0x502E, 1), (0x5030, 0)): code += put(a, v)
code += [f'lda {0x5800 + 16 * 64 + 2 + 1}', 'sta 0x22']
# SD: create a 1500-byte file (two ack blocks), read 4 bytes back from offset 1024
path = 'NESPC/System/t'
code += cmd(0xC9) + mcu(0x0A, *s(path)) + cmd(0xCC) + mcu(*struct.pack('<I', 1500)) + ['lda 0x40f0', 'sta 0x23']
code += ['ldx #0', 'w1:', 'lda #0x41', 'sta 0x40f0', 'inx', 'bne w1', 'w2:', 'sta 0x40f0', 'inx', 'bne w2',
         'w3:', 'sta 0x40f0', 'inx', 'bne w3', 'w4:', 'sta 0x40f0', 'inx', 'bne w4', 'lda 0x40f0', 'sta 0x24']
code += mcu(*[0x42] * 476) + cmd(0xCE) + cmd(0xC9) + mcu(1, *s(path)) + cmd(0xCF) + mcu(*struct.pack('<I', 1024))
code += cmd(0xCA) + mcu(4, 0, 0, 0) + [l for i in range(5) for l in ('lda 0x40f0', f'sta {0x25 + i}')] + cmd(0xCE)
# directory count of nespc/
code += cmd(0xC5) + mcu(1, *s('nespc')) + cmd(0xC6) + ['lda 0x40f0', 'sta 0x2a']
# adapter: adapter.s "receive"; keys to $0300+, mouse deltas summed
code += put(0x2b, 0) + ['loop:', 'lda 0x2002', 'bpl loop', 'lda #5', 'sta 0x4016', 'lda #4', 'sta 0x4016', 'ldx #8', 'low:',
 'lda 0x4017', 'lsr', 'ror 0x10', 'lsr', 'lsr', 'lsr', 'ror 0x11', 'lsr', 'ror 0x12', 'dex', 'bne low']
code += ['lda 0x4017', 'lsr', 'ror 0x13', 'lsr', 'lsr', 'lsr', 'ror 0x13', 'lsr', 'ror 0x13'] * 2
code += ['lda 0x4017', 'lsr', 'lsr', 'lsr', 'lsr', 'ror 0x13', 'lsr', 'ror 0x13',
 'lda 0x10', 'cmp #0x4b', 'bne loop', 'lda 0x11', 'cmp 0x14', 'beq loop', 'sta 0x14', 'and #0xf0', 'cmp #0xa0', 'bne other',
 'lda 0x12', 'beq loop', 'ldx 0x2b', 'sta 0x300,x', 'inc 0x2b', 'jmp loop',
 'other:', 'cmp #0xd0', 'bne mouse', 'lda 0x12', 'sta 0x33', 'lda 0x13', 'sta 0x34', 'jmp loop',
 'mouse:', 'cmp #0xb0', 'bne loop', 'lda 0x12', 'clc', 'adc 0x30', 'sta 0x30', 'lda 0x13', 'clc', 'adc 0x31', 'sta 0x31',
 'lda 0x12', 'sta 0x32', 'jmp loop']

prg = bytearray(0x8000)
body, labels = assemble(code)
prg[0x4000:0x4000 + len(body)] = body
prg[0] = 0x11
prg[0x7FFA:0x8000] = struct.pack('<3H', labels['loop'], 0xC000, labels['loop'])
hdr = bytes([0x4E, 0x45, 0x53, 0x1A, 2, 0, 0x50, 0x08, 0x03, 0, 7, 7, 0, 0, 0, 0])

exe = os.path.abspath(sys.argv[1])
d = tempfile.mkdtemp(); os.chdir(d); os.mkdir('sd'); os.mkfifo('midi.fifo')
open('t.nes', 'wb').write(hdr + prg)
port = 5900 + 10 + os.getpid() % 80
p = subprocess.Popen([exe, '-drive', 'file=t.nes', '-drive', 'if=sd,file=fat:rw:sd', '-vnc', f':{port - 5900}', '-monitor', 'stdio',
                      '-midi', 'midi.fifo', '-scale', '1', '-snapshot'], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
time.sleep(1)
if p.poll() is not None: sys.exit(p.stdout.read().decode())
v = socket.create_connection(('127.0.0.1', port))
def rx(n):
    b = b''
    while len(b) < n: b += v.recv(n - len(b))
    return b
rx(12); v.sendall(b'RFB 003.008\n'); rx(rx(1)[0]); v.sendall(b'\x01'); rx(4); v.sendall(b'\x01'); rx(20); rx(struct.unpack('>I', rx(4))[0])
def mon(c): p.stdin.write((c + '\n').encode()); p.stdin.flush(); time.sleep(0.4)
def key(k):
    for down in (1, 0): v.sendall(struct.pack('>BBHI', 4, down, 0, k))
def ptr(x, y, b=0): v.sendall(struct.pack('>BBHH', 5, b, x, y)); time.sleep(0.2)
for k in (ord('H'), ord('i'), 0xff52): key(k)
time.sleep(0.5); mon('type ok'); ptr(40, 30); ptr(50, 25); time.sleep(0.5)
mf = os.open('midi.fifo', os.O_WRONLY); os.write(mf, bytes([0x90, 60, 100])); time.sleep(0.4); mon('x/2bx 0x33'); os.write(mf, bytes([62, 90])); time.sleep(0.4); mon('x/2bx 0x33'); mon('midi 62 0')
for c in ('x/16bx 0x20', 'x/8bx 0x30', 'x/12bx 0x300', 'info cart'): mon(c)
mon('quit')
out = p.communicate(timeout=10)[0].decode()
print(out)
print('sd file', os.path.getsize('sd/nespc/system/t'), sorted(os.listdir('sd/nespc')))
