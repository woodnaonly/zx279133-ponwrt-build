#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check a custom GHASH instruction sequence in a restricted PPU ALU model.

Requires the pinned build/npu-re decoder and host cryptography. This emits
no firmware and models neither packet I/O, timing, nor shared SA state.
"""

import hmac
import random
import struct

import npisa as isa
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from cryptography.hazmat.primitives.ciphers.aead import AESGCM


MASK = (1 << 32) - 1
X, V, Z = range(2, 6), range(6, 10), range(10, 14)
BIT, SELECT, TMP, ZERO, REDUCTION = range(14, 19)


def program():
    words = []

    def emit(f, **d):
        word = f.encode(d)
        words.append(word)
        if isa.hazards(words[-2:]):
            words.insert(len(words) - 1, isa.parse('nop', 0, {}))

    def movi(dst, value, width=32):
        emit(isa.Movi, dst=dst, imm=value, width=width, cond=isa.ALWAYS, x=0)

    def alu(f, dst, src, operand, op=None):
        args = ({'imm': operand} if f in (isa.Shli, isa.Shri, isa.LogicImm)
                else {'src2': operand * 32})
        if op is not None:
            args['op'] = op
        emit(f, dst=dst * 32, src=src * 32, width=32, swidth=32, **args)

    movi(ZERO * 32, 0)
    movi(REDUCTION * 32 + 16, 0xe100, 16)
    movi(REDUCTION * 32, 0, 16)
    for r in Z:
        movi(r * 32, 0)
    movi(32 + 16, 127, 8)
    start = len(words)
    alu(isa.Shri, BIT, X[0], 31)
    alu(isa.Sub, SELECT, ZERO, BIT)
    for z, v in zip(Z, V):
        alu(isa.LogicReg, TMP, v, SELECT, 'and')
        alu(isa.LogicReg, z, z, TMP, 'xor')
    alu(isa.LogicImm, BIT, V[-1], 1, 'and')
    for i in range(3, 0, -1):
        alu(isa.Shli, TMP, V[i - 1], 31)
        alu(isa.Shri, V[i], V[i], 1)
        alu(isa.LogicReg, V[i], V[i], TMP, 'or')
    alu(isa.Shri, V[0], V[0], 1)
    alu(isa.Sub, SELECT, ZERO, BIT)
    alu(isa.LogicReg, TMP, REDUCTION, SELECT, 'and')
    alu(isa.LogicReg, V[0], V[0], TMP, 'xor')
    for i in range(3):
        alu(isa.Shri, TMP, X[i + 1], 31)
        alu(isa.Shli, X[i], X[i], 1)
        alu(isa.LogicReg, X[i], X[i], TMP, 'or')
    alu(isa.Shli, X[-1], X[-1], 1)
    end = len(words) + 1
    emit(isa.Loop, start=start, target=end, k=8)
    if len(words) != end or isa.hazards(words):
        raise ValueError('unexpected loop layout or ALU dependency')
    return words


LOGIC = {'and': int.__and__, 'or': int.__or__, 'xor': int.__xor__}


def execute(words, x, h):
    decoded = [isa.decode(w, pc) for pc, w in enumerate(words)]
    return execute_decoded(decoded, x, h)


def execute_decoded(decoded, x, h):
    r = [0] * 32
    r[2:10] = struct.unpack('>8I', x + h)

    def read(bit, width):
        return (r[bit // 32] >> (bit % 32)) & ((1 << width) - 1)

    pc = steps = 0
    while 0 <= pc < len(decoded):
        steps += 1
        if steps > 128 * len(decoded):
            raise ValueError('instruction budget exceeded')
        f, d = decoded[pc]
        pc += 1
        if f is isa.Nop:
            continue
        if f is isa.Loop and d['k'] == 8:
            count = read(48, 8)
            if count:
                r[1] -= 1 << 16
            pc = d['start'] if count else d['target']
            continue
        if f is isa.Movi and d['cond'] == isa.ALWAYS and not d['x']:
            value = d['imm']
        elif f in (isa.Sub, isa.Shli, isa.Shri, isa.LogicImm, isa.LogicReg):
            a = read(d['src'], d['width'])
            b = d['imm'] if 'imm' in d else read(d['src2'], d['swidth'])
            if f is isa.Sub:
                value = a - b
            elif f is isa.Shli:
                value = a << b
            elif f is isa.Shri:
                value = a >> b
            else:
                value = LOGIC[d['op']](a, b)
        else:
            raise ValueError(f'unsupported instruction at PC {pc - 1}: {f}, {d}')
        reg, bit = divmod(d['dst'], 32)
        mask = ((1 << d['width']) - 1) << bit
        if mask > MASK or d.get('rest'):
            raise ValueError(f'unsupported register field at PC {pc - 1}')
        r[reg] = (r[reg] & ~mask) | ((value << bit) & mask)
    if pc != len(decoded):
        raise ValueError(f'out-of-range exit PC {pc}')
    return struct.pack('>4I', *(r[i] for i in Z)), steps


def xor(a, b):
    return bytes(x ^ y for x, y in zip(a, b, strict=True))


def tag(decoded, key, nonce, aad, ciphertext):
    aes = Cipher(algorithms.AES(key), modes.ECB()).encryptor()
    h, pad = struct.unpack('16s16s', aes.update(bytes(16) + nonce + b'\0\0\0\1'))
    state = bytes(16)
    for data in (aad, ciphertext, struct.pack('>QQ', len(aad) * 8, len(ciphertext) * 8)):
        for pos in range(0, len(data), 16):
            block = data[pos:pos + 16].ljust(16, b'\0')
            state, _ = execute_decoded(decoded, xor(state, block), h)
    return xor(state, pad)


def check():
    words = program()
    decoded = [isa.decode(w, pc) for pc, w in enumerate(words)]
    for pc, (f, d) in enumerate(decoded):
        text = f.text(d, lambda t: f'#{t}')
        if isa.parse(text, pc, {}) != words[pc]:
            raise ValueError(f'instruction failed text round trip at PC {pc}')
    zero = bytes(16)
    c = bytes.fromhex('0388dace60b6a392f328c2b971b2fe78')
    h = bytes.fromhex('66e94bd4ef8a2c3b884cfa59ca342b2e')
    product, steps = execute(words, c, h)
    if product.hex() != '5e2ec746917062882c85b0685353deb7' or (
            tag(decoded, zero, bytes(12), b'', c).hex() != 'ab6e47d42cec13bdf53a67b21257bddf'):
        raise ValueError('AES-GCM zero-key known-answer mismatch')
    if execute(words, zero, h) != (zero, steps) or execute(words, c, zero) != (zero, steps):
        raise ValueError('zero operand or fixed instruction count mismatch')

    rng = random.Random(840)
    sizes = (0, 1, 15, 16, 17, 31, 32, 33, 128, 1472)
    for seq, size in enumerate(sizes, 1):
        key, salt = rng.randbytes(16), rng.randbytes(4)
        iv = struct.pack('>Q', seq)
        aad = struct.pack('>II', 0x01020304, seq)
        nonce = salt + iv
        sealed = AESGCM(key).encrypt(nonce, rng.randbytes(size), aad)
        ciphertext, expected = sealed[:-16], sealed[-16:]
        actual = tag(decoded, key, nonce, aad, ciphertext)
        if not hmac.compare_digest(expected, actual):
            raise ValueError(f'RFC4106-shaped tag mismatch at length {size}')
        if hmac.compare_digest(expected, tag(decoded, key, nonce, xor(aad, b'\0' * 7 + b'\1'), ciphertext)):
            raise ValueError(f'sequence change was not detected at length {size}')
        if size and hmac.compare_digest(expected, tag(decoded, key, nonce, aad,
                                                      ciphertext[:-1] + bytes([ciphertext[-1] ^ 1]))):
            raise ValueError(f'ciphertext change was not detected at length {size}')
    print(f'GHASH: {len(words)} encoded words, {steps} modeled instructions per block')
    print(f'Known answers and {len(sizes)} RFC4106-shaped positive/negative tag cases passed')


if __name__ == '__main__':
    check()
