# SPDX-License-Identifier: MIT
"""Run the kernel's busiest atomic instructions without a trap.

The Cortex-A53 has no LSE atomics, so each one costs an exception and lse_el1.c. Most of those come from a few places,
above all recount's time accounting: 12 for every exception taken from user space. Those instructions become a branch
to an exclusive load and store. If that fails once (another CPU, or a page table EL2 protects) or the address is not
aligned, the original instruction runs and traps as before."""
from __future__ import annotations

import struct

VENEER_WORDS = 20
ORIGINAL_WORD = 18  # where a veneer keeps the instruction it replaces

# recount: user/kernel transitions and context switches; then locks, reference counts and zone allocation, each seen
# more than 60 times a second in a Recovery boot. Only C code: a veneer needs a valid stack.
SITES = (
    (0xFFFFFE0009B8692C, 0xF8210108), (0xFFFFFE0009F3C474, 0xF8220129), (0xFFFFFE0009F3D290, 0xF8230108),
    (0xFFFFFE0009F4229C, 0x88EB7D0A), (0xFFFFFE0009F42788, 0x88EB7D0A), (0xFFFFFE0009F43460, 0x88AEFD2D),
    (0xFFFFFE0009F43BF4, 0xF8290109), (0xFFFFFE0009F44464, 0xF8690108), (0xFFFFFE0009F44B90, 0x88E87D2A),
    (0xFFFFFE0009F45358, 0xF8691108), (0xFFFFFE0009F462C8, 0xB8A80008), (0xFFFFFE0009F46350, 0xB8A80028),
    (0xFFFFFE0009F465CC, 0xB8A90009), (0xFFFFFE0009F474FC, 0xC8E87C01), (0xFFFFFE0009F4772C, 0xC8E97C08),
    (0xFFFFFE0009F479E4, 0xB8A83009), (0xFFFFFE0009F47A44, 0xB8681008), (0xFFFFFE0009F515E0, 0xF8280128),
    (0xFFFFFE0009F517FC, 0xF8280128), (0xFFFFFE0009F551D8, 0xB83001EF), (0xFFFFFE0009F55228, 0xB82101EF),
    (0xFFFFFE0009F55230, 0xB82101F0), (0xFFFFFE0009F552B0, 0xB8210189), (0xFFFFFE0009F552CC, 0xB82A0129),
    (0xFFFFFE0009F552D4, 0xB82901E9), (0xFFFFFE0009F55400, 0xB8310210), (0xFFFFFE0009F55450, 0xB830016B),
    (0xFFFFFE0009F55458, 0xB8300160), (0xFFFFFE0009F5548C, 0xB83001AA), (0xFFFFFE0009F554A8, 0xB82C014A),
    (0xFFFFFE0009F554B0, 0xB82A016A), (0xFFFFFE0009F555A8, 0xB8310210), (0xFFFFFE0009F555F8, 0xB830016B),
    (0xFFFFFE0009F55600, 0xB8300160), (0xFFFFFE0009F55634, 0xB83001AA), (0xFFFFFE0009F55650, 0xB82C014A),
    (0xFFFFFE0009F55658, 0xB82A016A), (0xFFFFFE0009F56A18, 0xB8290108), (0xFFFFFE0009F56AC0, 0xB8290108),
    (0xFFFFFE0009F581B0, 0x78290108), (0xFFFFFE0009F58410, 0xB8290108), (0xFFFFFE0009F589B0, 0x78290108),
    (0xFFFFFE0009F58C68, 0xB8290108), (0xFFFFFE0009F5A908, 0xF8283128), (0xFFFFFE0009F5CB90, 0xF8281148),
    (0xFFFFFE0009F608D8, 0xF8291108), (0xFFFFFE0009F61A28, 0xB8740008), (0xFFFFFE0009F6959C, 0xC8AB7D8D),
    (0xFFFFFE0009F889B4, 0xB8280008), (0xFFFFFE0009FA708C, 0xB8A80268), (0xFFFFFE0009FA7D88, 0xB8A802A8),
    (0xFFFFFE000A046620, 0x88E17F22), (0xFFFFFE000A046850, 0x88A2FF3F), (0xFFFFFE000A05CCE8, 0xB8280048),
    (0xFFFFFE000A05CEB0, 0xB8680028), (0xFFFFFE000A08BE0C, 0x78E83128), (0xFFFFFE000A08BE80, 0x78E83128),
    (0xFFFFFE000A08C198, 0x78EB31A9), (0xFFFFFE000A08CE40, 0x78EA116A), (0xFFFFFE000A08CE80, 0x78E81128),
    (0xFFFFFE000A08E930, 0x78F31148), (0xFFFFFE000A0A5488, 0xB82812E8), (0xFFFFFE000A0A7ECC, 0x88A8FD2A),
    (0xFFFFFE000A0B777C, 0xC8A87D20), (0xFFFFFE000A0B77C0, 0xC8AA7D09), (0xFFFFFE000A13FAFC, 0xB8290114),
    (0xFFFFFE000A13FBA4, 0x88A2FD3F), (0xFFFFFE000A144F90, 0xC8E27D48), (0xFFFFFE000A144FA4, 0xB8290108),
)

# On the way in from user space the kernel turns pointer authentication on if SCTLR_EL1 says it is off, which is always
# so here, and EL2 has to trap the write. tbnz w0, #31 -> b: treat it as on. The bits do nothing on this CPU.
PAC_ENABLE = (0xFFFFFE0009ECDAE4, 0x37F80100, 0x14000008)


def is_supported(w: int) -> bool:
    rn, size = (w >> 5) & 31, w >> 30
    if rn == 31:
        return False
    if (w & 0x3F200C00) == 0x38200000:  # LDADD, LDCLR, LDEOR, LDSET, SWP
        return (w >> 12) & 15 in (0, 1, 2, 3, 8)
    return (w & 0x3FA07C00) == 0x08A07C00 and size >= 2  # CAS


def branch(src: int, dst: int) -> int:
    return 0x14000000 | (((dst - src) >> 2) & 0x3FFFFFF)


def veneer(w: int, va: int, back: int) -> bytes:
    size, rs, rn, rt = w >> 30, (w >> 16) & 31, (w >> 5) & 31, w & 31
    sf = 0x80000000 if size == 3 else 0
    t0, t1, t2 = [r for r in range(9, 16) if r not in (rs, rn, rt)][:3]
    save = [0xA9BE03E0 | t1 << 10 | t0, 0xF9000BE0 | t2]    # stp t0, t1, [sp, #-32]!; str t2, [sp, #16]
    restore = [0xF9400BE0 | t2, 0xA8C203E0 | t1 << 10 | t0]
    code = list(save)
    fails = []
    if size:
        code.append(0x92400000 | (size - 1) << 10 | rn << 5 | t0)  # and t0, rn, #(bytes - 1)
        fails.append((len(code), t0))
        code.append(0)
    code.append(size << 30 | 0x085FFC00 | rn << 5 | t0)     # ldaxr t0, [rn]
    if (w & 0x3FA07C00) == 0x08A07C00:
        code.append(sf | 0x4A000000 | rs << 16 | t0 << 5 | t1)  # eor t1, t0, rs
        code.append(sf | 0x35000000 | 3 << 5 | t1)              # cbnz t1, past the store: the value differs
        new, old = rt, rs
    else:
        op = (w >> 12) & 15
        new, old = (rs if op == 8 else t1), rt
        if op != 8:
            base = {0: 0x0B000000, 1: 0x0A200000, 2: 0x4A000000, 3: 0x2A000000}[op]
            code.append(sf | base | rs << 16 | t0 << 5 | t1)
    code.append(size << 30 | 0x0800FC00 | t2 << 16 | rn << 5 | new)  # stlxr t2, new, [rn]
    fails.append((len(code), t2))
    code.append(0)
    code.append(sf | 0x2A0003E0 | t0 << 16 | old)           # mov old, t0
    code += restore
    code.append(branch(va + 4 * len(code), back))
    if len(code) > ORIGINAL_WORD - 2:
        raise AssertionError("veneer too long")
    code += [0xD503201F] * (ORIGINAL_WORD - 2 - len(code))
    for at, reg in fails:
        code[at] = 0x35000000 | (ORIGINAL_WORD - 2 - at) << 5 | reg  # cbnz wreg
    code += restore + [w]
    code.append(branch(va + 4 * len(code), back))
    assert len(code) == VENEER_WORDS
    return struct.pack(f"<{VENEER_WORDS}I", *code)


def install(kc: bytearray, inj, start: int, end: int, *, allow_already_patched: bool = False) -> int:
    """Put the veneers at `start`, below `end`. Returns their size. `kc` may hold those of an earlier run."""
    old = bytes(kc)
    if start + len(SITES) * VENEER_WORDS * 4 > end:
        raise RuntimeError("no room for the inline atomics")
    for i, (va, orig) in enumerate(SITES):
        got = inj.rd32(old, va)
        if got != orig and not (allow_already_patched and (got & 0xFC000000) == 0x14000000):
            raise RuntimeError(f"unexpected atomic @ {va:#x}: {got:#010x} != {orig:#010x}")
        at = start + i * VENEER_WORDS * 4
        kc[inj.off(at):inj.off(at) + VENEER_WORDS * 4] = veneer(orig, at, va + 4)
        inj.wr32(kc, va, branch(va, at))
    va, orig, new = PAC_ENABLE
    got = inj.rd32(old, va)
    if got != orig and not (allow_already_patched and got == new):
        raise RuntimeError(f"unexpected pointer authentication check @ {va:#x}: {got:#010x} != {orig:#010x}")
    inj.wr32(kc, va, new)
    return len(SITES) * VENEER_WORDS * 4
